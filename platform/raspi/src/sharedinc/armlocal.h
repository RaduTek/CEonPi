//
// CEonPi BSP: BCM2836/2837 ARM local block ("QA7": core timers, mailboxes,
// interrupt routing), byte offsets from ARM_LOCAL_PA_BASE (raspi2
// image_cfg.h; the BCM2835 has no such block). From the BCM2836 ARM-local
// peripherals documentation and Linux irq-bcm2836 / bcm2836 SMP code; not
// all verified on our boards (see the SMP plan, mp.c).
//
#ifndef __ARMLOCAL_H__
#define __ARMLOCAL_H__

#define ARMLOCAL_CONTROL            0x00    // timer clock source / increment
#define ARMLOCAL_PRESCALER          0x08    // core timer prescaler
#define ARMLOCAL_GPU_INT_ROUTING    0x0C    // bits 1:0 = core that gets GPU IRQs

// Per core n (0-3)
#define ARMLOCAL_MBOX_INT_CTRL(n)   (0x50 + 4 * (n))    // bits 0-3: mailbox 0-3 IRQ enable
#define ARMLOCAL_IRQ_SOURCE(n)      (0x60 + 4 * (n))    // pending IRQ sources of core n
#define ARMLOCAL_MBOX_SET(n, m)     (0x80 + 0x10 * (n) + 4 * (m))   // write: set bits
#define ARMLOCAL_MBOX_RDCLR(n, m)   (0xC0 + 0x10 * (n) + 4 * (m))   // read; write 1s to clear

// ARMLOCAL_IRQ_SOURCE bits
#define ARMLOCAL_SRC_MBOX(m)        (1 << (4 + (m)))
#define ARMLOCAL_SRC_GPU            (1 << 8)
#define ARMLOCAL_SRC_PMU            (1 << 9)
#define ARMLOCAL_SRC_LOCAL_TIMER    (1 << 11)

// The firmware's ARM stub parks cores 1-3 polling their mailbox 3; writing a
// physical entry address there (then SEV) starts the core at that address.
#define ARMLOCAL_START_MBOX         3

// The mailbox the OAL uses for inter-processor interrupts.
#define ARMLOCAL_IPI_MBOX           0

#endif // __ARMLOCAL_H__
