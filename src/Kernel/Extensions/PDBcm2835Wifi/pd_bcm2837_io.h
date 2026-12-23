/*
 * What the Wi-Fi and Bluetooth drivers of the Pi 3 both need: mapping a peripheral, GPIO functions, and the
 * firmware's GPIO expander, which holds the power lines of the radio (mailbox property interface; tag
 * numbers as in FreeBSD's bcm2835_firmware.h, BSD-2-Clause).
 *
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#ifndef PD_BCM2837_IO_H
#define PD_BCM2837_IO_H

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/OSAtomic.h>
#include <kern/task.h>

#define PD_PERIPH_PHYS          0x3F000000u
#define PD_GPIO_PHYS            (PD_PERIPH_PHYS + 0x200000u)
#define PD_UART0_PHYS           (PD_PERIPH_PHYS + 0x201000u)
#define PD_EMMC_PHYS            (PD_PERIPH_PHYS + 0x300000u)
#define PD_MBOX_PHYS            (PD_PERIPH_PHYS + 0x00B880u)

#define PD_GPIO_FSEL_ALT0       4u
#define PD_GPIO_FSEL_ALT3       7u
#define PD_GPIO_PULL_NONE       0u
#define PD_GPIO_PULL_UP         2u

#define PD_EXP_BT_ON            128u    /* expander line 0 */
#define PD_EXP_WL_ON            129u    /* expander line 1 */

static inline IOMemoryMap *
pd_map(uint32_t phys, uint32_t len)
{
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(phys, len, kIODirectionOutIn);
	if (d == NULL) {
		return NULL;
	}
	IOMemoryMap *m = d->map(kIOMapAnywhere | kIOMapInhibitCache);
	d->release();
	return m;
}

static inline volatile uint32_t *
pd_reg(IOMemoryMap *m, uint32_t off)
{
	return (volatile uint32_t *)(m->getVirtualAddress() + off);
}

static inline uint32_t
pd_gpio_function(IOMemoryMap *gpio, int pin)
{
	return (*pd_reg(gpio, 4 * (pin / 10)) >> (3 * (pin % 10))) & 7;
}

static inline void
pd_gpio_set_function(IOMemoryMap *gpio, int pin, uint32_t fn)
{
	volatile uint32_t *r = pd_reg(gpio, 4 * (pin / 10));
	*r = (*r & ~(7u << (3 * (pin % 10)))) | (fn << (3 * (pin % 10)));
}

/* BCM2835 ARM Peripherals, GPPUD and GPPUDCLKn */
static inline void
pd_gpio_set_pull(IOMemoryMap *gpio, int pin, uint32_t pull)
{
	*pd_reg(gpio, 0x94) = pull;
	IODelay(20);
	*pd_reg(gpio, 0x98 + 4 * (pin / 32)) = 1u << (pin % 32);
	IODelay(20);
	*pd_reg(gpio, 0x94) = 0;
	*pd_reg(gpio, 0x98 + 4 * (pin / 32)) = 0;
}

/*
 * One property tag with in/out values. Other drivers use the same mailbox without a lock, so the answer is
 * taken from the message buffer, which the firmware marks, not only from the read FIFO.
 */
static inline bool
pd_mbox_property(uint32_t tag, uint32_t *values, uint32_t count)
{
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapInhibitCache, 4096, 0x3FFFF000ULL);
	IOMemoryMap *mb = pd_map(PD_MBOX_PHYS, 0x40);
	bool ok = false;

	if (buf != NULL && mb != NULL) {
		volatile uint32_t *m = (volatile uint32_t *)buf->getBytesNoCopy();
		uint32_t i = 0;
		m[i++] = 0;
		m[i++] = 0;
		m[i++] = tag;
		m[i++] = count * 4;
		m[i++] = count * 4;
		for (uint32_t k = 0; k < count; k++) {
			m[i++] = values[k];
		}
		m[i++] = 0;
		m[0] = i * 4;
		OSMemoryBarrier();

		uint32_t msg = (((uint32_t)buf->getPhysicalAddress() & 0x3FFFFFFFu) | 0xC0000000u) | 8;
		for (int n = 0; n < 10000 && (*pd_reg(mb, 0x18) & 0x80000000u); n++) {
			IODelay(10);
		}
		*pd_reg(mb, 0x20) = msg;
		for (int n = 0; n < 2000; n++) {
			if (!(*pd_reg(mb, 0x18) & 0x40000000u) && *pd_reg(mb, 0x00) == msg) {
				break;
			}
			if (m[1] != 0) {
				IOSleep(1);
				break;
			}
			IOSleep(1);
		}
		OSMemoryBarrier();
		if (m[1] == 0x80000000u) {
			for (uint32_t k = 0; k < count; k++) {
				values[k] = m[5 + k];
			}
			ok = true;
		}
	}
	OSSafeReleaseNULL(mb);
	OSSafeReleaseNULL(buf);
	return ok;
}

static inline bool
pd_expander_set(uint32_t line, uint32_t on)
{
	uint32_t v[2] = { line, on };
	return pd_mbox_property(0x00038041, v, 2);
}

#endif
