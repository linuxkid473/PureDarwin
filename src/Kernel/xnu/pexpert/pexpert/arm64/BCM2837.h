#ifndef _PEXPERT_ARM_BCM2837_H
#define _PEXPERT_ARM_BCM2837_H

// Raspberry Pi 3B: Broadcom BCM2837, four Cortex-A53 at ARMv8.0. No 16KB translation granule, so 4KB
// pages, and no GIC: the timer and the inter-processor mailboxes come from the BCM2836 "ARM local"
// controller at 0x40000000, the peripherals' interrupts from the VideoCore ARMCTRL controller at
// peripheral base + 0xB200 (PDBcm2835IC). The peripheral window is at ARM physical 0x3F000000.

#define NO_MONITOR 1
#define NO_ECORE 1

#define BCM2837
#define ARM_ARCH_TIMER

#define __ARM_ARCH__              8
#define __ARM_VMSA__              8
#define __ARM_VFP__               4
#define __ARM_COHERENT_CACHE__    1
#define __ARM_DEBUG__             7
#if !ARM_LARGE_MEMORY
#define __ARM64_PMAP_SUBPAGE_L1__ 1
#endif
// No __ARM_PAN_AVAILABLE__: PAN is ARMv8.1 and Cortex-A53 is ARMv8.0

#ifndef ASSEMBLER

// pe_serial.c's PL011 (UART0), picked by "arm,pl011" on /arm-io/uart0
#define PL011_UART

#define BCM2837_PERIPH_BASE_PHYS      0x3F000000ULL
#define BCM2837_UART0_BASE_PHYS       0x3F201000ULL
#define BCM2837_UART0_SIZE            0x1000ULL

// BCM2836 ARM-local peripherals (QA7): per-core timer and mailbox interrupt routing
#define BCM2837_LOCAL_BASE_PHYS       0x40000000ULL
#define BCM2837_LOCAL_SIZE            0x100ULL
#define BCM2837_LOCAL_TIMER_IRQCNTL   0x40  // + 4 * core: bits 0-3 nCNT{PS,PNS,HP,V}IRQ IRQ enable, bits 4-7 FIQ enable
#define BCM2837_LOCAL_MBOX_IRQCNTL    0x50  // + 4 * core: bits 0-3 mailbox 0-3 IRQ enable
#define BCM2837_LOCAL_IRQ_SOURCE      0x60  // + 4 * core: pending IRQ sources, below
#define BCM2837_LOCAL_MBOX_SET        0x80  // + 0x10 * core + 4 * mailbox: write sets bits
#define BCM2837_LOCAL_MBOX_CLR        0xC0  // + 0x10 * core + 4 * mailbox: write 1 clears bits
#define BCM2837_SRC_CNTPSIRQ          (1u << 0)
#define BCM2837_SRC_CNTPNSIRQ         (1u << 1)
#define BCM2837_SRC_CNTHPIRQ          (1u << 2)
#define BCM2837_SRC_CNTVIRQ           (1u << 3)   // the virtual timer, which xnu programs
#define BCM2837_SRC_MBOX(n)           (1u << (4 + (n)))
#define BCM2837_SRC_GPU               (1u << 8)   // everything behind the ARMCTRL controller
#define BCM2837_SRC_PMU               (1u << 9)
#define BCM2837_TIMER_IRQ_CNTV        (1u << 3)
#define BCM2837_IPI_MAILBOX           0           // mailbox 0 of the target core carries the scheduler IPI

#define BCM2837_PUT32(addr, value) do { *((volatile uint32_t *) addr) = value; } while(0)
#define BCM2837_GET32(addr) *((volatile uint32_t *) addr)

// no fixed panic log: the console has the panic, see model_dep.c
#endif // ! ASSEMBLER

#endif // ! _PEXPERT_ARM_BCM2837_H
