#ifndef SEIDO_ARM_H
#define SEIDO_ARM_H

#include "types.h"

/* ARM60: the ARMv3 instruction set, run here in the 32 bit modes (the 3DO
 * never uses the old 26 bit ones), wired big-endian. No coprocessor: its
 * instructions take the undefined instruction trap. */

enum {
    ARM_MODE_USR = 0x10, ARM_MODE_FIQ = 0x11, ARM_MODE_IRQ = 0x12,
    ARM_MODE_SVC = 0x13, ARM_MODE_ABT = 0x17, ARM_MODE_UND = 0x1B,
};

#define ARM_N 0x80000000u
#define ARM_Z 0x40000000u
#define ARM_C 0x20000000u
#define ARM_V 0x10000000u
#define ARM_I 0x00000080u
#define ARM_F 0x00000040u

typedef struct arm_bus {
    void *ctx;
    /* size 1 or 4; addresses of words are aligned by the caller */
    u32  (*read)(void *ctx, u32 addr, unsigned size);
    void (*write)(void *ctx, u32 addr, u32 value, unsigned size);
    /* Memory the CPU may read instructions and data from directly: the
     * pages map[addr >> ARM_PAGE_BITS], NULL when the bus has to be asked.
     * Writes go straight in only where wmap has the page. */
    u8 **map, **wmap;
} arm_bus_t;

#define ARM_PAGE_BITS 16

typedef struct arm {
    u32 r[16];
    u32 cpsr;
    /* banked registers: 0 user/system, 1 FIQ, 2 IRQ, 3 SVC, 4 abort, 5 undefined */
    u32 r13_bank[6], r14_bank[6], spsr_bank[6];
    u32 r8_usr[5], r8_fiq[5];   /* r8 to r12 */

    bool fiq_line, irq_line;    /* levels driven by the rest of the machine */
    /* set by the bus when an access it was asked for does not complete:
     * the instruction takes the data abort trap */
    bool data_abort;
    u64  aborts;
    /* set by the bus when a write resets the CPU without a cold start:
     * after the instruction, the CPU goes to the reset vector in SVC
     * mode, with R14 and SPSR telling where it was */
    bool soft_reset;
    u64  soft_resets;
    s64  cycles;                /* left to run in the current slice */
    u64  total;                 /* cycles run since reset */

    u64 interrupts;             /* FIQs and IRQs taken */
    u64 illegal;                /* undefined instructions run */
    u32 illegal_pc, illegal_op;
    u64 swis;
    u32 last_swi;

    arm_bus_t bus;
} arm_t;

void arm_reset(arm_t *a);
/* Runs until cycles has been used up (it may overrun by one instruction). */
void arm_run(arm_t *a, s64 cycles);
/* One instruction; returns the cycles it took. */
int  arm_step(arm_t *a);
void arm_set_fiq(arm_t *a, bool level);
void arm_set_irq(arm_t *a, bool level);
/* The general register n as seen from mode (for the debugger and tests). */
u32  arm_reg_mode(const arm_t *a, int mode, int n);

/* Disassembles the instruction op found at pc into out. */
void arm_dasm(u32 pc, u32 op, char *out, size_t cap);

#endif
