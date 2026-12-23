/*
 * SDIO over the Arasan host controller (BCM2835 ARM Peripherals, chapter 5), polled and PIO. On the Pi 3 this
 * controller reaches the radio on GPIO 34-39; the SD card has to be on SDHOST.
 *
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#ifndef PD_SDIO_H
#define PD_SDIO_H

#include "pd_bcm2837_io.h"

struct PDSDIO {
	IOMemoryMap *regs;
	uint32_t baseHz;
	uint32_t blockSize[3];

	bool init();
	void release();
	/* 0 on success, an errno otherwise */
	int command(uint32_t cmdtm, uint32_t arg, uint32_t *resp);
	bool setClock(uint32_t hz);
	int identify();
	int rw52(bool write, int func, uint32_t addr, uint8_t *val);
	/* len bytes; incr steps the address, otherwise it names a FIFO */
	int rw53(bool write, int func, uint32_t addr, void *data, uint32_t len, bool incr);
	int setBlockSize(int func, uint32_t size);
	bool cardInterrupt();

private:
	int transfer(bool write, int func, uint32_t addr, uint8_t *data, uint32_t blksz, uint32_t count,
	    bool blockMode, bool incr);
	bool wait(uint32_t mask, uint32_t us);
	void resetLines(uint32_t mask);
	uint32_t rd(uint32_t off) const { return *pd_reg(regs, off); }
	void wr(uint32_t off, uint32_t v)
	{
		*pd_reg(regs, off) = v;
		/* two writes within two card clocks can lose the second one */
		IODelay(slow ? 6 : 1);
	}
	bool slow;
};

#endif
