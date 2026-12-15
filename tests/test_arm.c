/* Tests for the ARM60 core. Programs are put together by hand, one word an
 * instruction, with the small encoders below (no assembler). Every test is
 * run twice: once with the memory reached through the page map, once
 * through the bus functions. */
#include "arm.h"

#include <stdio.h>
#include <string.h>

static int checks, fails;

#define CHECK_EQ(a, b) do { \
    unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
    checks++; \
    if (a_ != b_) { \
        fails++; \
        printf("FAIL %s:%d (%s): %s = 0x%llX, expected 0x%llX\n", __FILE__, __LINE__, \
               mapped ? "map" : "bus", #a, a_, b_); \
    } \
} while (0)

#define CHECK_STR(a, b) do { \
    checks++; \
    if (strcmp((a), (b)) != 0) { \
        fails++; \
        printf("FAIL %s:%d: \"%s\", expected \"%s\"\n", __FILE__, __LINE__, (a), (b)); \
    } \
} while (0)

/* ---- flat 1 MB machine ---------------------------------------------------- */

static u8 ram[0x100000];
static u8 *map[1u << (32 - ARM_PAGE_BITS)];
static arm_t cpu;
static u32 org;
static bool mapped;

/* addresses from 0x40000000 up are refused by the bus (data abort) */
#define REFUSED 0x40000000u

static u32 flat_read(void *ctx, u32 addr, unsigned size)
{
    (void)ctx;
    if (addr >= REFUSED) {
        cpu.data_abort = true;
        return 0;
    }
    return be_read(&ram[addr & 0xFFFFF], size);
}

static void flat_write(void *ctx, u32 addr, u32 value, unsigned size)
{
    (void)ctx;
    if (addr >= REFUSED) {
        cpu.data_abort = true;
        return;
    }
    be_write(&ram[addr & 0xFFFFF], value, size);
}

#define CODE  0x1000u
#define DATA  0x8000u

static void begin(void)
{
    memset(ram, 0, sizeof ram);
    memset(map, 0, sizeof map);
    if (mapped)
        for (u32 i = 0; i < sizeof ram >> ARM_PAGE_BITS; i++)
            map[i] = ram + (i << ARM_PAGE_BITS);
    cpu.bus = (arm_bus_t){ .read = flat_read, .write = flat_write, .map = map, .wmap = map };
    arm_reset(&cpu);
    cpu.r[15] = CODE;
    org = CODE;
}

static void emit(u32 op)
{
    be_write(&ram[org], op, 4);
    org += 4;
}

/* runs until the PC reaches the end of what was emitted, or n steps */
static void run_to_end(int n)
{
    while (cpu.r[15] != org && n-- > 0)
        arm_step(&cpu);
}

/* ---- encoders ------------------------------------------------------------- */

#define AL 0xEu
enum { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN };

/* data processing with an 8 bit immediate rotated right by rot*2 */
static u32 dpi(u32 cond, u32 opc, int s, int rd, int rn, u32 imm, u32 rot)
{
    return cond << 28 | 1u << 25 | opc << 21 | (u32)s << 20 | (u32)rn << 16 | (u32)rd << 12 | rot << 8 | imm;
}

/* data processing with a register shifted by an immediate */
static u32 dpr(u32 cond, u32 opc, int s, int rd, int rn, int rm, u32 type, u32 amount)
{
    return cond << 28 | opc << 21 | (u32)s << 20 | (u32)rn << 16 | (u32)rd << 12 | amount << 7 | type << 5 | (u32)rm;
}

/* data processing with a register shifted by a register */
static u32 dprr(u32 opc, int s, int rd, int rn, int rm, u32 type, int rs)
{
    return AL << 28 | opc << 21 | (u32)s << 20 | (u32)rn << 16 | (u32)rd << 12 | (u32)rs << 8 | type << 5 | 0x10 | (u32)rm;
}

/* single transfer with a 12 bit offset */
static u32 ldst(int load, int byte, int pre, int up, int wb, int rd, int rn, u32 off)
{
    return AL << 28 | 1u << 26 | (u32)pre << 24 | (u32)up << 23 | (u32)byte << 22 | (u32)wb << 21 |
           (u32)load << 20 | (u32)rn << 16 | (u32)rd << 12 | off;
}

static u32 ldm(int load, int pre, int up, int s, int wb, int rn, u32 list)
{
    return AL << 28 | 4u << 25 | (u32)pre << 24 | (u32)up << 23 | (u32)s << 22 | (u32)wb << 21 |
           (u32)load << 20 | (u32)rn << 16 | list;
}

static u32 branch(u32 cond, int link, u32 from, u32 to)
{
    return cond << 28 | 5u << 25 | (u32)link << 24 | (((to - from - 8) >> 2) & 0xFFFFFF);
}

static void set_flags(u32 nzcv)
{
    cpu.cpsr = (cpu.cpsr & 0x0FFFFFFF) | nzcv << 28;
}

static u32 flags(void)
{
    return cpu.cpsr >> 28;
}

/* ---- tests ---------------------------------------------------------------- */

static void test_data_processing(void)
{
    begin();
    emit(dpi(AL, MOV, 0, 0, 0, 0x03, 4));        /* mov r0, #0x03000000 */
    emit(dpi(AL, ADD, 0, 1, 0, 0x28, 0));        /* add r1, r0, #0x28 */
    emit(dpi(AL, MVN, 0, 2, 0, 0, 0));           /* mvn r2, #0 */
    emit(dpi(AL, ADD, 1, 3, 2, 1, 0));           /* adds r3, r2, #1: 0, C, Z */
    run_to_end(10);
    CHECK_EQ(cpu.r[0], 0x03000000);
    CHECK_EQ(cpu.r[1], 0x03000028);
    CHECK_EQ(cpu.r[2], 0xFFFFFFFF);
    CHECK_EQ(cpu.r[3], 0);
    CHECK_EQ(flags(), 0x6); /* Z C */

    /* overflow both ways */
    begin();
    emit(dpi(AL, MOV, 0, 0, 0, 0x02, 1));        /* mov r0, #0x80000000 */
    emit(dpi(AL, SUB, 1, 1, 0, 1, 0));           /* subs r1, r0, #1: V, C */
    run_to_end(10);
    CHECK_EQ(cpu.r[1], 0x7FFFFFFF);
    CHECK_EQ(flags(), 0x3); /* C V */
    begin();
    emit(dpi(AL, MVN, 0, 0, 0, 0x02, 1));        /* mvn r0, #0x80000000 */
    emit(dpi(AL, ADD, 1, 1, 0, 1, 0));           /* adds r1, r0, #1: N V */
    run_to_end(10);
    CHECK_EQ(cpu.r[1], 0x80000000);
    CHECK_EQ(flags(), 0x9);

    /* adc, sbc, rsc with the carry in */
    begin();
    cpu.r[0] = 5; cpu.r[1] = 7;
    set_flags(0x2);
    emit(dpr(AL, ADC, 0, 2, 0, 1, 0, 0));        /* adc r2, r0, r1 = 13 */
    emit(dpr(AL, SBC, 0, 3, 0, 1, 0, 0));        /* sbc r3, r0, r1 = -2 (C set) */
    run_to_end(10);
    CHECK_EQ(cpu.r[2], 13);
    CHECK_EQ(cpu.r[3], 0xFFFFFFFE);
    begin();
    cpu.r[0] = 5; cpu.r[1] = 7;
    set_flags(0x0);
    emit(dpr(AL, SBC, 1, 3, 1, 0, 0, 0));        /* sbcs r3, r1, r0 = 1, C */
    emit(dpr(AL, RSC, 0, 4, 1, 0, 0, 0));        /* rsc r4, r1, r0 = 5 - 7 - 0 */
    run_to_end(10);
    CHECK_EQ(cpu.r[3], 1);
    CHECK_EQ(cpu.r[4], 0xFFFFFFFE);

    /* logic, test and compare */
    begin();
    cpu.r[0] = 0xF0F0; cpu.r[1] = 0x0FF0;
    emit(dpr(AL, AND, 0, 2, 0, 1, 0, 0));
    emit(dpr(AL, EOR, 0, 3, 0, 1, 0, 0));
    emit(dpr(AL, ORR, 0, 4, 0, 1, 0, 0));
    emit(dpr(AL, BIC, 0, 5, 0, 1, 0, 0));
    emit(dpr(AL, CMP, 1, 0, 1, 0, 0, 0));        /* cmp r1, r0: N, no C */
    run_to_end(10);
    CHECK_EQ(cpu.r[2], 0x00F0);
    CHECK_EQ(cpu.r[3], 0xFF00);
    CHECK_EQ(cpu.r[4], 0xFFF0);
    CHECK_EQ(cpu.r[5], 0xF000);
    CHECK_EQ(flags(), 0x8);
    begin();
    cpu.r[0] = 1;
    emit(dpr(AL, CMN, 1, 0, 0, 0, 0, 0));        /* cmn r0, r0 */
    emit(dpi(AL, TEQ, 1, 0, 0, 1, 0));           /* teq r0, #1: Z */
    run_to_end(10);
    CHECK_EQ(flags(), 0x4);

    /* PC as an operand reads 8 ahead, 12 with a shift by register */
    begin();
    cpu.r[1] = 0;
    emit(dpr(AL, MOV, 0, 0, 0, 15, 0, 0));       /* mov r0, pc */
    emit(dprr(ADD, 0, 2, 15, 1, 0, 1));          /* add r2, pc, r1 lsl r1 */
    run_to_end(10);
    CHECK_EQ(cpu.r[0], CODE + 8);
    CHECK_EQ(cpu.r[2], CODE + 4 + 12);
}

static void test_shifts(void)
{
    begin();
    cpu.r[0] = 0x80000001;
    emit(dpr(AL, MOV, 1, 1, 0, 0, 0, 1));        /* movs r1, r0, lsl #1: C */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 2);
    CHECK_EQ(flags(), 0x2);
    begin();
    cpu.r[0] = 0x80000001;
    emit(dpr(AL, MOV, 1, 1, 0, 0, 1, 0));        /* movs r1, r0, lsr #32: 0, C */
    emit(dpr(AL, MOV, 0, 2, 0, 0, 2, 4));        /* mov r2, r0, asr #4 */
    emit(dpr(AL, MOV, 0, 3, 0, 0, 3, 4));        /* mov r3, r0, ror #4 */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 0);
    CHECK_EQ(flags(), 0x6);
    CHECK_EQ(cpu.r[2], 0xF8000000);
    CHECK_EQ(cpu.r[3], 0x18000000);
    begin();
    cpu.r[0] = 3;
    set_flags(0x2);
    emit(dpr(AL, MOV, 1, 1, 0, 0, 3, 0));        /* movs r1, r0, rrx */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 0x80000001);
    CHECK_EQ(flags(), 0xA);

    /* by register: 0 keeps the carry, 32 and more */
    begin();
    cpu.r[0] = 0x80000001; cpu.r[2] = 0; cpu.r[3] = 32; cpu.r[4] = 33; cpu.r[5] = 36;
    set_flags(0x2);
    emit(dprr(MOV, 1, 1, 0, 0, 0, 2));           /* movs r1, r0, lsl r2 */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 0x80000001);
    CHECK_EQ(flags(), 0xA);
    begin();
    cpu.r[0] = 0x80000001; cpu.r[3] = 32; cpu.r[4] = 33; cpu.r[5] = 36;
    emit(dprr(MOV, 1, 1, 0, 0, 0, 3));           /* lsl 32: 0, C = bit 0 */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 0);
    CHECK_EQ(flags(), 0x6);
    begin();
    cpu.r[0] = 0x80000001; cpu.r[4] = 33; cpu.r[5] = 36;
    emit(dprr(MOV, 1, 1, 0, 0, 1, 4));           /* lsr 33: 0, no C */
    emit(dprr(MOV, 0, 2, 0, 0, 2, 4));           /* asr 33: sign */
    emit(dprr(MOV, 0, 3, 0, 0, 3, 5));           /* ror 36 = ror 4 */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 0);
    CHECK_EQ(flags(), 0x4);
    CHECK_EQ(cpu.r[2], 0xFFFFFFFF);
    CHECK_EQ(cpu.r[3], 0x18000000);
}

static void test_conditions(void)
{
    static const u32 expect[16] = { /* with N=1 Z=0 C=1 V=0 */
        0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0,
    };
    for (u32 c = 0; c < 16; c++) {
        begin();
        set_flags(0xA);
        emit(dpi(c, MOV, 0, 0, 0, 1, 0));
        run_to_end(3);
        CHECK_EQ(cpu.r[0], expect[c]);
    }
}

static void test_transfers(void)
{
    begin();
    cpu.r[0] = DATA;
    cpu.r[1] = 0x11223344;
    emit(ldst(0, 0, 1, 1, 0, 1, 0, 4));          /* str r1, [r0, #4] */
    emit(ldst(1, 0, 1, 1, 0, 2, 0, 4));          /* ldr r2, [r0, #4] */
    emit(ldst(1, 1, 1, 1, 0, 3, 0, 5));          /* ldrb r3, [r0, #5]: big-endian */
    emit(ldst(0, 1, 1, 1, 0, 1, 0, 8));          /* strb r1, [r0, #8] */
    emit(ldst(1, 0, 1, 1, 0, 4, 0, 6));          /* ldr r4, [r0, #6]: rotated */
    emit(ldst(1, 0, 0, 1, 0, 5, 0, 4));          /* ldr r5, [r0], #4 */
    emit(ldst(1, 0, 1, 0, 1, 6, 0, 4));          /* ldr r6, [r0, #-4]! */
    run_to_end(10);
    CHECK_EQ(be_read(&ram[DATA + 4], 4), 0x11223344);
    CHECK_EQ(cpu.r[2], 0x11223344);
    CHECK_EQ(cpu.r[3], 0x22);
    CHECK_EQ(ram[DATA + 8], 0x44);
    CHECK_EQ(cpu.r[4], 0x33441122);
    CHECK_EQ(cpu.r[5], 0);
    CHECK_EQ(cpu.r[6], 0);
    CHECK_EQ(cpu.r[0], DATA);

    /* literal from the code, as the compilers make them */
    begin();
    emit(ldst(1, 0, 1, 1, 0, 0, 15, 0));         /* ldr r0, [pc, #0] */
    emit(dpi(AL, MOV, 0, 1, 0, 0, 0));
    emit(0xCAFEBABE);
    org -= 4;
    run_to_end(5);
    CHECK_EQ(cpu.r[0], 0xCAFEBABE);

    /* register offset, scaled */
    begin();
    cpu.r[0] = DATA; cpu.r[1] = 3;
    be_write(&ram[DATA + 12], 0x55667788, 4);
    emit(AL << 28 | 1u << 26 | 1u << 25 | 1u << 24 | 1u << 23 | 1u << 20 | 0u << 16 | 2u << 12 | 2u << 7 | 1); /* ldr r2, [r0, r1, lsl #2] */
    run_to_end(5);
    CHECK_EQ(cpu.r[2], 0x55667788);

    /* swp */
    begin();
    cpu.r[0] = DATA; cpu.r[1] = 0xAABBCCDD;
    be_write(&ram[DATA], 0x01020304, 4);
    emit(AL << 28 | 0x01000090 | 0u << 16 | 2u << 12 | 1);   /* swp r2, r1, [r0] */
    emit(AL << 28 | 0x01400090 | 0u << 16 | 3u << 12 | 1);   /* swpb r3, r1, [r0] */
    run_to_end(5);
    CHECK_EQ(cpu.r[2], 0x01020304);
    CHECK_EQ(cpu.r[3], 0xAA);
    CHECK_EQ(ram[DATA], 0xDD);
}

static void test_blocks(void)
{
    begin();
    cpu.r[13] = DATA + 0x100;
    for (int i = 0; i < 4; i++)
        cpu.r[i] = 0x100 + (u32)i;
    cpu.r[14] = 0xE;
    emit(ldm(0, 1, 0, 0, 1, 13, 0x400F));        /* stmdb sp!, {r0-r3, lr} */
    emit(dpi(AL, MOV, 0, 0, 0, 0, 0));
    emit(dpi(AL, MOV, 0, 3, 0, 0, 0));
    emit(ldm(1, 0, 1, 0, 1, 13, 0x400F));        /* ldmia sp!, {r0-r3, lr} */
    run_to_end(10);
    CHECK_EQ(cpu.r[13], DATA + 0x100);
    CHECK_EQ(cpu.r[0], 0x100);
    CHECK_EQ(cpu.r[3], 0x103);
    CHECK_EQ(cpu.r[14], 0xE);
    CHECK_EQ(be_read(&ram[DATA + 0x100 - 20], 4), 0x100);
    CHECK_EQ(be_read(&ram[DATA + 0x100 - 4], 4), 0xE);

    /* stm of pc stores 12 ahead; ib and da */
    begin();
    cpu.r[0] = DATA;
    emit(ldm(0, 1, 1, 0, 0, 0, 0x8000));         /* stmib r0, {pc} */
    emit(ldm(0, 0, 0, 0, 1, 0, 0x0003));         /* stmda r0!, {r0, r1} */
    run_to_end(5);
    CHECK_EQ(be_read(&ram[DATA + 4], 4), CODE + 12);
    CHECK_EQ(cpu.r[0], DATA - 8);
    CHECK_EQ(be_read(&ram[DATA - 4], 4), DATA);

    /* return through ldm with pc */
    begin();
    cpu.r[13] = DATA;
    be_write(&ram[DATA], CODE + 0x40, 4);
    emit(ldm(1, 0, 1, 0, 1, 13, 0x8000));        /* ldmia sp!, {pc} */
    run_to_end(1);
    CHECK_EQ(cpu.r[15], CODE + 0x40);
    CHECK_EQ(cpu.r[13], DATA + 4);
}

static void test_branches_and_multiply(void)
{
    begin();
    emit(branch(AL, 1, org, CODE + 0x20));       /* bl */
    org = CODE + 0x20;
    emit(dpi(AL, MOV, 0, 0, 0, 7, 0));
    run_to_end(5);
    CHECK_EQ(cpu.r[14], CODE + 4);
    CHECK_EQ(cpu.r[0], 7);

    /* backwards loop: count r0 down from 5 */
    begin();
    emit(dpi(AL, MOV, 0, 0, 0, 5, 0));
    emit(dpi(AL, ADD, 0, 1, 1, 2, 0));           /* add r1, r1, #2 */
    emit(dpi(AL, SUB, 1, 0, 0, 1, 0));           /* subs r0, r0, #1 */
    emit(branch(0x1, 0, org, CODE + 4));         /* bne */
    run_to_end(100);
    CHECK_EQ(cpu.r[1], 10);

    begin();
    cpu.r[1] = 1000; cpu.r[2] = 0xFFFFFFFF; cpu.r[3] = 5;
    emit(AL << 28 | 0x00000090 | 1u << 20 | 0u << 16 | 2u << 8 | 1);         /* muls r0, r1, r2 */
    emit(AL << 28 | 0x00200090 | 4u << 16 | 3u << 12 | 1u << 8 | 1);         /* mla r4, r1, r1, r3 */
    run_to_end(5);
    CHECK_EQ(cpu.r[0], (u32)-1000);
    CHECK_EQ(flags() & 0xC, 0x8);
    CHECK_EQ(cpu.r[4], 1000005);
}

static void test_modes(void)
{
    /* SWI saves the status and enters SVC; movs pc, lr comes back */
    begin();
    cpu.cpsr = ARM_MODE_USR;
    cpu.r[13] = 0x1111;
    cpu.r13_bank[3] = 0x2222;
    emit(0xEF000042);                            /* swi 0x42 */
    emit(dpi(AL, MOV, 0, 5, 0, 9, 0));
    be_write(&ram[0x08], dpr(AL, MOV, 1, 15, 0, 14, 0, 0), 4); /* movs pc, lr */
    arm_step(&cpu);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_SVC);
    CHECK_EQ(cpu.r[13], 0x2222);
    CHECK_EQ(cpu.r[14], CODE + 4);
    CHECK_EQ(cpu.last_swi, 0x42);
    run_to_end(5);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_USR);
    CHECK_EQ(cpu.r[13], 0x1111);
    CHECK_EQ(cpu.r[5], 9);

    /* FIQ: banked r8 to r14, return with subs pc, lr, #4 */
    begin();
    cpu.cpsr = ARM_MODE_SVC;
    cpu.r[8] = 0x88;
    emit(dpi(AL, MOV, 0, 0, 0, 1, 0));
    emit(dpi(AL, MOV, 0, 1, 0, 2, 0));
    be_write(&ram[0x1C], dpi(AL, MOV, 0, 8, 0, 0x77, 0), 4);
    be_write(&ram[0x20], dpi(AL, SUB, 1, 15, 14, 4, 0), 4);
    arm_step(&cpu);
    arm_set_fiq(&cpu, true);
    arm_step(&cpu);                              /* takes the FIQ */
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_FIQ);
    CHECK_EQ(cpu.cpsr & (ARM_I | ARM_F), ARM_I | ARM_F);
    arm_set_fiq(&cpu, false);
    arm_step(&cpu);
    CHECK_EQ(cpu.r[8], 0x77);
    arm_step(&cpu);                              /* subs pc, lr, #4 */
    CHECK_EQ(cpu.r[15], CODE + 4);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_SVC);
    CHECK_EQ(cpu.r[8], 0x88);
    CHECK_EQ(cpu.interrupts, 1);
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 2);

    /* mrs and msr: the flags in user mode, the whole word in SVC */
    begin();
    cpu.cpsr = ARM_MODE_SVC | ARM_I | ARM_F;
    cpu.r[0] = 0xF0000000 | ARM_MODE_IRQ;
    emit(AL << 28 | 0x0129F000 | 0);             /* msr cpsr_cf, r0 */
    emit(AL << 28 | 0x010F0000 | 1u << 12);      /* mrs r1, cpsr */
    run_to_end(5);
    CHECK_EQ(cpu.r[1], 0xF0000000 | ARM_MODE_IRQ);
    begin();
    cpu.cpsr = ARM_MODE_USR;
    cpu.r[0] = 0x40000000 | ARM_MODE_SVC;
    emit(AL << 28 | 0x0129F000 | 0);
    run_to_end(5);
    CHECK_EQ(cpu.cpsr, 0x40000000 | ARM_MODE_USR);

    /* stm with ^ stores the user registers */
    begin();
    cpu.cpsr = ARM_MODE_USR;
    cpu.r[13] = 0xAAAA;
    cpu.cpsr = ARM_MODE_USR;
    arm_step(&cpu); /* nothing emitted yet: runs a zero word (andeq), harmless */
    begin();
    cpu.r13_bank[0] = 0xAAAA;
    cpu.r[0] = DATA;
    emit(ldm(0, 0, 1, 1, 0, 0, 0x2000));         /* stmia r0, {sp}^ */
    run_to_end(3);
    CHECK_EQ(be_read(&ram[DATA], 4), 0xAAAA);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_SVC);

    /* undefined instruction */
    begin();
    emit(0xEE000F10);                            /* mcr: no coprocessor */
    arm_step(&cpu);
    CHECK_EQ(cpu.r[15], 0x04);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_UND);
    CHECK_EQ(cpu.illegal, 1);
    CHECK_EQ(cpu.illegal_pc, CODE);
}

static void test_aborts(void)
{
    /* a load the bus refuses: nothing changes, the trap comes with lr at
     * the instruction plus 8 */
    begin();
    cpu.r[0] = REFUSED;
    cpu.r[1] = 0x1234;
    emit(ldst(1, 0, 0, 1, 0, 1, 0, 4));          /* ldr r1, [r0], #4 */
    arm_step(&cpu);
    CHECK_EQ(cpu.r[15], 0x10);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_ABT);
    CHECK_EQ(cpu.r[14], CODE + 8);
    CHECK_EQ(arm_reg_mode(&cpu, ARM_MODE_SVC, 0), REFUSED);
    CHECK_EQ(cpu.r[1], 0x1234);
    CHECK_EQ(cpu.aborts, 1);
    CHECK_EQ(cpu.spsr_bank[4] & 0x1F, ARM_MODE_SVC);

    /* ldm with writeback: the base keeps its value */
    begin();
    cpu.r[0] = REFUSED - 4;
    cpu.r[2] = 0x22;
    emit(ldm(1, 0, 1, 0, 1, 0, 0x0006));         /* ldmia r0!, {r1, r2} */
    arm_step(&cpu);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_ABT);
    CHECK_EQ(cpu.r[0], REFUSED - 4);
    CHECK_EQ(cpu.r[2], 0x22);

    /* a store */
    begin();
    cpu.r[0] = REFUSED;
    emit(ldst(0, 1, 1, 1, 1, 1, 0, 1));          /* strb r1, [r0, #1]! */
    arm_step(&cpu);
    CHECK_EQ(cpu.cpsr & 0x1F, ARM_MODE_ABT);
    CHECK_EQ(arm_reg_mode(&cpu, ARM_MODE_SVC, 0), REFUSED);
}

static void test_dasm(void)
{
    char s[96];
    arm_dasm(0x20, 0xE3A00403, s, sizeof s);
    CHECK_STR(s, "mov r0, #0x3000000");
    arm_dasm(0x24, 0xE280F028, s, sizeof s);
    CHECK_STR(s, "add pc, r0, #0x28");
    arm_dasm(0x1000, 0xEBFFFFFE, s, sizeof s);
    CHECK_STR(s, "bl 0x00001000");
    arm_dasm(0, 0xE92D400F, s, sizeof s);
    CHECK_STR(s, "stmdb sp!, {r0-r3, lr}");
    arm_dasm(0, 0xE5902000, s, sizeof s);
    CHECK_STR(s, "ldr r2, [r0, #0x0]");
    arm_dasm(0, 0x1A000000, s, sizeof s);
    CHECK_STR(s, "bne 0x00000008");
    arm_dasm(0, 0xEF000042, s, sizeof s);
    CHECK_STR(s, "swi 0x000042");
}

int main(void)
{
    for (int pass = 0; pass < 2; pass++) {
        mapped = pass == 0;
        test_data_processing();
        test_shifts();
        test_conditions();
        test_transfers();
        test_blocks();
        test_branches_and_multiply();
        test_modes();
        test_aborts();
    }
    test_dasm();
    printf("arm: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
