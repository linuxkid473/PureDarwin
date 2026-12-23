/*
 * SDIO over the Arasan host controller. Commands and registers: SD Specifications Part E1 (SDIO simplified),
 * BCM2835 ARM Peripherals chapter 5.
 *
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#include "pd_sdio.h"

#include <sys/errno.h>

#define kBLKSIZECNT     0x04
#define kARG1           0x08
#define kCMDTM          0x0c
#define kRESP0          0x10
#define kDATA           0x20
#define kSTATUS         0x24
#define kCONTROL0       0x28
#define kCONTROL1       0x2c
#define kINTERRUPT      0x30
#define kIRPT_MASK      0x34
#define kIRPT_EN        0x38

#define INT_CMD_DONE    (1u << 0)
#define INT_DATA_DONE   (1u << 1)
#define INT_WRITE_RDY   (1u << 4)
#define INT_READ_RDY    (1u << 5)
#define INT_CARD        (1u << 8)
#define INT_ERRORS      0x017f0000u

#define TM_BLKCNT       (1u << 1)
#define TM_READ         (1u << 4)
#define TM_MULTI        (1u << 5)
#define CMD_RESP_48     (2u << 16)
#define CMD_RESP_48B    (3u << 16)
#define CMD_CRC         (1u << 19)
#define CMD_IDX         (1u << 20)
#define CMD_DATA        (1u << 21)
#define CMD(n)          ((uint32_t)(n) << 24)

#define R4              CMD_RESP_48
#define R5              (CMD_RESP_48 | CMD_CRC | CMD_IDX)
#define R6              (CMD_RESP_48 | CMD_CRC | CMD_IDX)
#define R1B             (CMD_RESP_48B | CMD_CRC | CMD_IDX)

bool
PDSDIO::init()
{
	regs = pd_map(PD_EMMC_PHYS, 0x100);
	IOMemoryMap *gpio = pd_map(PD_GPIO_PHYS, 0xa0);
	if (regs == NULL || gpio == NULL) {
		OSSafeReleaseNULL(gpio);
		return false;
	}

	/* SD1 on GPIO 34-39 (ALT3): clock without a pull, command and data pulled up */
	for (int pin = 34; pin <= 39; pin++) {
		pd_gpio_set_function(gpio, pin, PD_GPIO_FSEL_ALT3);
		pd_gpio_set_pull(gpio, pin, pin == 34 ? PD_GPIO_PULL_NONE : PD_GPIO_PULL_UP);
	}
	/* the radio's slow clock is GPCLK2 on GPIO 43, which the firmware sets up */
	IOLog("PDBcm2835Wifi: GPIO 43 function %u (4 is the 32 kHz clock)\n", pd_gpio_function(gpio, 43));
	gpio->release();

	/* clock id 1 is the EMMC clock */
	uint32_t v[2] = { 1, 1 };
	pd_mbox_property(0x00038001, v, 2);
	v[0] = 1;
	v[1] = 0;
	if (!pd_mbox_property(0x00030002, v, 2) || v[1] == 0) {
		IOLog("PDBcm2835Wifi: the firmware gave no EMMC clock rate\n");
		return false;
	}
	baseHz = v[1];

	slow = true;
	wr(kCONTROL0, 0);
	wr(kCONTROL1, 1u << 24);        /* reset the host */
	for (int i = 0; (rd(kCONTROL1) & (1u << 24)) != 0; i++) {
		if (i == 1000) {
			IOLog("PDBcm2835Wifi: host reset did not finish\n");
			return false;
		}
		IODelay(100);
	}
	wr(kIRPT_EN, 0);                /* nothing to the interrupt controller */
	wr(kIRPT_MASK, 0xffffffffu);    /* but everything recorded */
	wr(kINTERRUPT, 0xffffffffu);
	return setClock(400000);
}

void
PDSDIO::release()
{
	OSSafeReleaseNULL(regs);
}

bool
PDSDIO::setClock(uint32_t hz)
{
	uint32_t div = 1;
	while (baseHz / (2 * div) > hz && div < 0x3ff) {
		div++;
	}

	uint32_t c1 = rd(kCONTROL1) & ~(1u << 2);
	wr(kCONTROL1, c1);
	c1 &= ~0x000fffc0u;
	c1 |= (div & 0xff) << 8;
	c1 |= ((div >> 8) & 3) << 6;
	c1 |= 0xeu << 16;               /* data timeout */
	c1 |= 1u;                       /* internal clock on */
	wr(kCONTROL1, c1);
	for (int i = 0; i < 1000 && (rd(kCONTROL1) & (1u << 1)) == 0; i++) {
		IODelay(100);
	}
	if ((rd(kCONTROL1) & (1u << 1)) == 0) {
		IOLog("PDBcm2835Wifi: the card clock is not stable\n");
		return false;
	}
	wr(kCONTROL1, rd(kCONTROL1) | (1u << 2));
	IODelay(100);
	slow = hz < 1000000;
	return true;
}

bool
PDSDIO::wait(uint32_t mask, uint32_t us)
{
	for (uint32_t waited = 0;; waited += 1) {
		uint32_t irq = rd(kINTERRUPT);
		if ((irq & INT_ERRORS) != 0) {
			return false;
		}
		if ((irq & mask) == mask) {
			*pd_reg(regs, kINTERRUPT) = mask;
			return true;
		}
		if (waited >= us) {
			return false;
		}
		IODelay(1);
	}
}

void
PDSDIO::resetLines(uint32_t mask)
{
	wr(kCONTROL1, rd(kCONTROL1) | mask);
	for (int i = 0; i < 1000 && (rd(kCONTROL1) & mask) != 0; i++) {
		IODelay(10);
	}
	wr(kINTERRUPT, 0xffffffffu & ~INT_CARD);
}

int
PDSDIO::command(uint32_t cmdtm, uint32_t arg, uint32_t *resp)
{
	for (int i = 0; (rd(kSTATUS) & ((cmdtm & CMD_DATA) ? 3u : 1u)) != 0; i++) {
		if (i == 100000) {
			resetLines(3u << 25);
			break;
		}
		IODelay(10);
	}
	wr(kINTERRUPT, 0xffffffffu & ~INT_CARD);
	wr(kARG1, arg);
	wr(kCMDTM, cmdtm);
	if (!wait(INT_CMD_DONE, 100000)) {
		int err = (rd(kINTERRUPT) & (1u << 16)) ? ETIMEDOUT : EIO;
		resetLines(1u << 25);
		return err;
	}
	if (resp != NULL) {
		*resp = rd(kRESP0);
	}
	return 0;
}

int
PDSDIO::identify()
{
	uint32_t r = 0, rca = 0;

	command(CMD(0), 0, NULL);
	int err = command(CMD(5) | R4, 0, &r);
	if (err != 0) {
		IOLog("PDBcm2835Wifi: nothing answers CMD5 (%d), is the radio powered?\n", err);
		return err;
	}
	uint32_t ocr = r & 0x00ffff00u;
	for (int i = 0;; i++) {
		if ((err = command(CMD(5) | R4, ocr & 0x00300000u, &r)) != 0) {
			return err;
		}
		if (r & 0x80000000u) {
			break;
		}
		if (i == 100) {
			return ETIMEDOUT;
		}
		IOSleep(10);
	}
	if ((err = command(CMD(3) | R6, 0, &rca)) != 0) {
		return err;
	}
	return command(CMD(7) | R1B, rca & 0xffff0000u, NULL);
}

int
PDSDIO::rw52(bool write, int func, uint32_t addr, uint8_t *val)
{
	uint32_t arg = ((uint32_t)func << 28) | ((addr & 0x1ffff) << 9);
	uint32_t r = 0;

	if (write) {
		arg |= (1u << 31) | *val;
	}
	int err = command(CMD(52) | R5, arg, &r);
	if (err == 0 && (r & 0xcb00) != 0) {
		err = EIO;
	}
	if (err == 0 && !write) {
		*val = r & 0xff;
	}
	return err;
}

int
PDSDIO::transfer(bool write, int func, uint32_t addr, uint8_t *data, uint32_t blksz, uint32_t count,
    bool blockMode, bool incr)
{
	uint32_t arg = ((uint32_t)func << 28) | ((addr & 0x1ffff) << 9);
	uint32_t n = blockMode ? count : blksz;
	uint32_t tm = CMD(53) | R5 | CMD_DATA, r = 0;

	arg |= (write ? 1u << 31 : 0) | (blockMode ? 1u << 27 : 0) | (incr ? 1u << 26 : 0) | (n & 0x1ff);
	if (!write) {
		tm |= TM_READ;
	}
	if (count > 1) {
		tm |= TM_MULTI | TM_BLKCNT;
	}
	wr(kBLKSIZECNT, (count << 16) | blksz);
	int err = command(tm, arg, &r);
	if (err != 0) {
		return err;
	}
	if ((r & 0xcb00) != 0) {
		resetLines(1u << 26);
		return EIO;
	}

	for (uint32_t b = 0; b < count; b++) {
		if (!wait(write ? INT_WRITE_RDY : INT_READ_RDY, 500000)) {
			resetLines(3u << 25);
			return EIO;
		}
		for (uint32_t i = 0; i < blksz; i += 4) {
			uint32_t w = 0, left = blksz - i < 4 ? blksz - i : 4;
			if (write) {
				memcpy(&w, data, left);
				*pd_reg(regs, kDATA) = w;
			} else {
				w = rd(kDATA);
				memcpy(data, &w, left);
			}
			data += left;
		}
	}
	if (!wait(INT_DATA_DONE, 500000)) {
		resetLines(3u << 25);
		return EIO;
	}
	return 0;
}

int
PDSDIO::rw53(bool write, int func, uint32_t addr, void *data, uint32_t len, bool incr)
{
	uint8_t *p = (uint8_t *)data;
	uint32_t bs = blockSize[func];

	while (len > 0) {
		uint32_t chunk, blocks = bs ? len / bs : 0;
		int err;

		if (blocks > 0) {
			if (blocks > 256) {
				blocks = 256;
			}
			chunk = blocks * bs;
			err = transfer(write, func, addr, p, bs, blocks, true, incr);
		} else {
			chunk = len > 512 ? 512 : len;
			err = transfer(write, func, addr, p, chunk, 1, false, incr);
		}
		if (err != 0) {
			return err;
		}
		p += chunk;
		len -= chunk;
		if (incr) {
			addr += chunk;
		}
	}
	return 0;
}

int
PDSDIO::setBlockSize(int func, uint32_t size)
{
	uint8_t lo = size & 0xff, hi = size >> 8;
	int err = rw52(true, 0, (uint32_t)func * 0x100 + 0x10, &lo);
	if (err == 0) {
		err = rw52(true, 0, (uint32_t)func * 0x100 + 0x11, &hi);
	}
	if (err == 0) {
		blockSize[func] = size;
	}
	return err;
}

/* DAT1 pulled low by the card, latched by the controller */
bool
PDSDIO::cardInterrupt()
{
	if ((rd(kINTERRUPT) & INT_CARD) == 0) {
		return false;
	}
	*pd_reg(regs, kINTERRUPT) = INT_CARD;
	return true;
}
