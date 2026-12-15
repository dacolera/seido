/* ARM60 interpreter, see arm.h.
 *
 * While an instruction runs, r[15] holds its address plus 8, as the
 * pipeline shows it to the program (plus 12 for the register that gives a
 * shift amount by register and for the PC stored by STR and STM). */
#include "arm.h"

#include <string.h>

static bool cond_table[16][16]; /* [condition][NZCV] */
static bool cond_ready;

static void make_cond_table(void)
{
    for (int f = 0; f < 16; f++) {
        bool n = f & 8, z = f & 4, c = f & 2, v = f & 1;
        bool r[16] = {
            z, !z, c, !c, n, !n, v, !v,
            c && !z, !c || z, n == v, n != v, !z && n == v, z || n != v, true, false,
        };
        for (int k = 0; k < 16; k++)
            cond_table[k][f] = r[k];
    }
    cond_ready = true;
}

static int bank_of(u32 mode)
{
    switch (mode & 0x1F) {
    case ARM_MODE_FIQ: return 1;
    case ARM_MODE_IRQ: return 2;
    case ARM_MODE_SVC: return 3;
    case ARM_MODE_ABT: return 4;
    case ARM_MODE_UND: return 5;
    default:           return 0;
    }
}

/* Moves the banked registers out of r[] for the old mode and in for the new. */
static void switch_mode(arm_t *a, u32 newmode)
{
    u32 old = a->cpsr & 0x1F;
    newmode &= 0x1F;
    if (old == newmode)
        return;
    int ob = bank_of(old), nb = bank_of(newmode);
    a->r13_bank[ob] = a->r[13];
    a->r14_bank[ob] = a->r[14];
    if (ob == 1 && nb != 1) {
        for (int i = 0; i < 5; i++) {
            a->r8_fiq[i] = a->r[8 + i];
            a->r[8 + i] = a->r8_usr[i];
        }
    } else if (ob != 1 && nb == 1) {
        for (int i = 0; i < 5; i++) {
            a->r8_usr[i] = a->r[8 + i];
            a->r[8 + i] = a->r8_fiq[i];
        }
    }
    a->r[13] = a->r13_bank[nb];
    a->r[14] = a->r14_bank[nb];
    a->cpsr = (a->cpsr & ~0x1Fu) | newmode;
}

static void set_cpsr(arm_t *a, u32 v)
{
    switch_mode(a, v & 0x1F);
    a->cpsr = v;
}

u32 arm_reg_mode(const arm_t *a, int mode, int n)
{
    int cur = bank_of(a->cpsr), want = bank_of((u32)mode);
    if (n < 8 || n == 15 || (n < 13 && (cur == 1) == (want == 1)) || (n >= 13 && cur == want))
        return a->r[n];
    if (n < 13)
        return want == 1 ? a->r8_fiq[n - 8] : a->r8_usr[n - 8];
    return n == 13 ? a->r13_bank[want] : a->r14_bank[want];
}

void arm_reset(arm_t *a)
{
    if (!cond_ready)
        make_cond_table();
    arm_bus_t bus = a->bus;
    *a = (arm_t){ 0 };
    a->bus = bus;
    a->cpsr = ARM_MODE_SVC | ARM_I | ARM_F;
    a->r[15] = 0;
}

void arm_set_fiq(arm_t *a, bool level) { a->fiq_line = level; }
void arm_set_irq(arm_t *a, bool level) { a->irq_line = level; }

/* ---- memory ------------------------------------------------------------- */

static inline u32 rd32(arm_t *a, u32 addr)
{
    addr &= ~3u;
    const u8 *p = a->bus.map[addr >> ARM_PAGE_BITS];
    if (p)
        return be_read(p + (addr & ((1u << ARM_PAGE_BITS) - 1)), 4);
    return a->bus.read(a->bus.ctx, addr, 4);
}

static inline u32 rd8(arm_t *a, u32 addr)
{
    const u8 *p = a->bus.map[addr >> ARM_PAGE_BITS];
    if (p)
        return p[addr & ((1u << ARM_PAGE_BITS) - 1)];
    return a->bus.read(a->bus.ctx, addr, 1) & 0xFF;
}

static inline void wr32(arm_t *a, u32 addr, u32 v)
{
    addr &= ~3u;
    u8 *p = a->bus.wmap[addr >> ARM_PAGE_BITS];
    if (p)
        be_write(p + (addr & ((1u << ARM_PAGE_BITS) - 1)), v, 4);
    else
        a->bus.write(a->bus.ctx, addr, v, 4);
}

static inline void wr8(arm_t *a, u32 addr, u32 v)
{
    u8 *p = a->bus.wmap[addr >> ARM_PAGE_BITS];
    if (p)
        p[addr & ((1u << ARM_PAGE_BITS) - 1)] = (u8)v;
    else
        a->bus.write(a->bus.ctx, addr, v & 0xFF, 1);
}

/* a word load from an address that is not aligned comes rotated */
static inline u32 load_word(arm_t *a, u32 addr)
{
    u32 v = rd32(a, addr);
    unsigned rot = (addr & 3) * 8;
    return rot ? (v << rot) | (v >> (32 - rot)) : v;
}

/* ---- exceptions ---------------------------------------------------------- */

static void exception(arm_t *a, u32 mode, u32 vector, u32 lr)
{
    u32 old = a->cpsr;
    switch_mode(a, mode);
    a->spsr_bank[bank_of(mode)] = old;
    a->r[14] = lr;
    a->cpsr |= ARM_I;
    if (mode == ARM_MODE_FIQ)
        a->cpsr |= ARM_F;
    a->r[15] = vector;
}

/* ---- instructions -------------------------------------------------------- */

typedef struct {
    arm_t *a;
    u32 pc;        /* address of the instruction */
    bool jumped;   /* r15 was written */
} ctx_t;

static inline u32 reg(ctx_t *c, int n)
{
    return c->a->r[n];
}

static inline void set_reg(ctx_t *c, int n, u32 v)
{
    if (n == 15) {
        c->a->r[15] = v & ~3u;
        c->jumped = true;
    } else {
        c->a->r[n] = v;
    }
}

static inline u32 ror32(u32 v, unsigned n)
{
    n &= 31;
    return n ? (v >> n) | (v << (32 - n)) : v;
}

/* The second operand of a data processing instruction and its carry out. */
static u32 operand2(ctx_t *c, u32 op, bool *carry, int *extra)
{
    arm_t *a = c->a;
    bool cin = (a->cpsr & ARM_C) != 0;
    if (op & (1u << 25)) {
        unsigned rot = ((op >> 8) & 15) * 2;
        u32 v = ror32(op & 0xFF, rot);
        *carry = rot ? (v >> 31) != 0 : cin;
        return v;
    }
    int rm = op & 15;
    unsigned type = (op >> 5) & 3;
    u32 v;
    unsigned n;
    if (op & 0x10) {
        /* amount in a register: the PC reads one word further on */
        *extra = 1;
        v = reg(c, rm) + (rm == 15 ? 4 : 0);
        n = reg(c, (op >> 8) & 15) & 0xFF;
        if (n == 0) {
            *carry = cin;
            return v;
        }
        switch (type) {
        case 0:
            if (n < 32) { *carry = (v >> (32 - n)) & 1; return v << n; }
            *carry = n == 32 ? (v & 1) : 0;
            return 0;
        case 1:
            if (n < 32) { *carry = (v >> (n - 1)) & 1; return v >> n; }
            *carry = n == 32 ? (v >> 31) : 0;
            return 0;
        case 2:
            if (n < 32) { *carry = (v >> (n - 1)) & 1; return (u32)((s32)v >> n); }
            *carry = v >> 31;
            return (v >> 31) ? 0xFFFFFFFFu : 0;
        default:
            n &= 31;
            if (n == 0) { *carry = v >> 31; return v; }
            *carry = (v >> (n - 1)) & 1;
            return ror32(v, n);
        }
    }
    v = reg(c, rm);
    n = (op >> 7) & 31;
    switch (type) {
    case 0:
        if (n == 0) { *carry = cin; return v; }
        *carry = (v >> (32 - n)) & 1;
        return v << n;
    case 1:
        if (n == 0) { *carry = v >> 31; return 0; }
        *carry = (v >> (n - 1)) & 1;
        return v >> n;
    case 2:
        if (n == 0) { *carry = v >> 31; return (v >> 31) ? 0xFFFFFFFFu : 0; }
        *carry = (v >> (n - 1)) & 1;
        return (u32)((s32)v >> n);
    default:
        if (n == 0) { /* RRX */
            *carry = v & 1;
            return (v >> 1) | (cin ? 0x80000000u : 0);
        }
        *carry = (v >> (n - 1)) & 1;
        return ror32(v, n);
    }
}

static int undefined(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    a->illegal++;
    a->illegal_pc = c->pc;
    a->illegal_op = op;
    exception(a, ARM_MODE_UND, 0x04, c->pc + 4);
    c->jumped = true;
    return 3;
}

/* An access the bus refused: registers stay as they were (the base is
 * not written back) and the abort trap returns to the instruction with
 * subs pc, lr, #8. */
static int data_abort(ctx_t *c)
{
    arm_t *a = c->a;
    a->data_abort = false;
    a->aborts++;
    exception(a, ARM_MODE_ABT, 0x10, c->pc + 8);
    c->jumped = true;
    return 3;
}

static int data_processing(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    unsigned opc = (op >> 21) & 15;
    bool s = (op >> 20) & 1;
    int rd = (op >> 12) & 15, rn = (op >> 16) & 15;
    int extra = 0;
    bool carry;
    u32 b = operand2(c, op, &carry, &extra);
    u32 x = reg(c, rn) + ((extra && rn == 15) ? 4 : 0);
    u32 r = 0, cpsr = a->cpsr;
    bool cin = (cpsr & ARM_C) != 0, write = true, arith = true, v = false;

    switch (opc) {
    case 0x0: case 0x8: r = x & b; arith = false; break;
    case 0x1: case 0x9: r = x ^ b; arith = false; break;
    case 0x2: case 0xA: /* x - b */
        r = x - b; carry = x >= b; v = ((x ^ b) & (x ^ r)) >> 31; break;
    case 0x3:           /* b - x */
        r = b - x; carry = b >= x; v = ((b ^ x) & (b ^ r)) >> 31; break;
    case 0x4: case 0xB:
        r = x + b; carry = r < x; v = (~(x ^ b) & (x ^ r)) >> 31; break;
    case 0x5:
        r = x + b + cin; carry = ((u64)x + b + cin) >> 32; v = (~(x ^ b) & (x ^ r)) >> 31; break;
    case 0x6:
        r = x - b - !cin; carry = (u64)x >= (u64)b + !cin; v = ((x ^ b) & (x ^ r)) >> 31; break;
    case 0x7:
        r = b - x - !cin; carry = (u64)b >= (u64)x + !cin; v = ((b ^ x) & (b ^ r)) >> 31; break;
    case 0xC: r = x | b; arith = false; break;
    case 0xD: r = b; arith = false; break;
    case 0xE: r = x & ~b; arith = false; break;
    default:  r = ~b; arith = false; break;
    }
    if (opc >= 8 && opc <= 11)
        write = false;
    if (arith && s)
        cpsr = (cpsr & ~ARM_V) | (v ? ARM_V : 0);

    if (s) {
        if (rd == 15 && write) {
            /* the mode's saved status comes back (return from exception) */
            u32 spsr = bank_of(a->cpsr) ? a->spsr_bank[bank_of(a->cpsr)] : a->cpsr;
            set_reg(c, 15, r);
            set_cpsr(a, spsr);
            return 3;
        }
        cpsr &= ~(ARM_N | ARM_Z | ARM_C);
        cpsr |= (r & 0x80000000u) | (r ? 0 : ARM_Z) | (carry ? ARM_C : 0);
        a->cpsr = cpsr;
    }
    if (write) {
        set_reg(c, rd, r);
        if (rd == 15)
            return 3 + extra;
    }
    return 1 + extra;
}

static int psr_transfer(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    bool spsr = (op >> 22) & 1;
    int b = bank_of(a->cpsr);
    if (!(op & (1u << 21))) { /* MRS */
        set_reg(c, (op >> 12) & 15, spsr ? (b ? a->spsr_bank[b] : a->cpsr) : a->cpsr);
        return 1;
    }
    u32 v;
    if (op & (1u << 25))
        v = ror32(op & 0xFF, ((op >> 8) & 15) * 2);
    else
        v = reg(c, op & 15);
    u32 mask = 0;
    if (op & (1u << 19)) mask |= 0xFF000000u;
    if (op & (1u << 16)) mask |= 0x000000FFu;
    if (op & (1u << 17)) mask |= 0x0000FF00u;
    if (op & (1u << 18)) mask |= 0x00FF0000u;
    if (spsr) {
        if (b)
            a->spsr_bank[b] = (a->spsr_bank[b] & ~mask) | (v & mask);
        return 1;
    }
    if ((a->cpsr & 0x1F) == ARM_MODE_USR)
        mask &= 0xFF000000u;     /* user mode only reaches the flags */
    u32 n = (a->cpsr & ~mask) | (v & mask);
    if (mask & 0xFF)
        n |= 0x10;               /* 32 bit modes only */
    set_cpsr(a, n);
    return 1;
}

static int multiply(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    int rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
    u32 s = reg(c, rs);
    u32 r = reg(c, rm) * s;
    if (op & (1u << 21))
        r += reg(c, rn);
    if (rd != 15)
        a->r[rd] = r;
    if (op & (1u << 20))
        a->cpsr = (a->cpsr & ~(ARM_N | ARM_Z)) | (r & 0x80000000u) | (r ? 0 : ARM_Z);
    /* the multiplier takes two bits of Rs a cycle and stops early */
    int cyc = 1;
    for (u32 t = s; t && cyc < 16; t >>= 2)
        cyc++;
    return cyc + ((op >> 21) & 1);
}

static int swap(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    u32 addr = reg(c, (op >> 16) & 15);
    u32 src = reg(c, op & 15);
    u32 v;
    if (op & (1u << 22)) {
        v = rd8(a, addr);
        wr8(a, addr, src);
    } else {
        v = load_word(a, addr);
        wr32(a, addr, src);
    }
    set_reg(c, (op >> 12) & 15, v);
    return 4;
}

static int single_transfer(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    bool pre = (op >> 24) & 1, up = (op >> 23) & 1, byte = (op >> 22) & 1;
    bool wb = (op >> 21) & 1, load = (op >> 20) & 1;
    int rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    u32 off;
    if (op & (1u << 25)) {
        if (op & 0x10)
            return undefined(c, op);
        bool carry;
        int extra = 0;
        off = operand2(c, op & ~(1u << 25), &carry, &extra);
    } else {
        off = op & 0xFFF;
    }
    u32 base = reg(c, rn);
    u32 addr = pre ? (up ? base + off : base - off) : base;
    u32 after = up ? base + off : base - off;

    if (load) {
        u32 v = byte ? rd8(a, addr) : load_word(a, addr);
        if (a->data_abort)
            return data_abort(c);
        if (!pre || wb)
            set_reg(c, rn, after);
        set_reg(c, rd, v);
        return rd == 15 ? 5 : 3;
    }
    u32 v = reg(c, rd) + (rd == 15 ? 4 : 0);
    if (byte)
        wr8(a, addr, v);
    else
        wr32(a, addr, v);
    if (a->data_abort)
        return data_abort(c);
    if (!pre || wb)
        set_reg(c, rn, after);
    return 2;
}

static int block_transfer(ctx_t *c, u32 op)
{
    arm_t *a = c->a;
    bool pre = (op >> 24) & 1, up = (op >> 23) & 1, sbit = (op >> 22) & 1;
    bool wb = (op >> 21) & 1, load = (op >> 20) & 1;
    int rn = (op >> 16) & 15;
    u32 list = op & 0xFFFF;
    int n = 0;
    for (u32 l = list; l; l &= l - 1)
        n++;
    u32 base = reg(c, rn);
    u32 start, after;
    if (n == 0) {
        /* an empty list moves r15 and the base by 16 words */
        list = 1u << 15;
        n = 16;
    }
    if (up) {
        start = pre ? base + 4 : base;
        after = base + 4u * (u32)n;
    } else {
        start = pre ? base - 4u * (u32)n : base - 4u * (u32)n + 4;
        after = base - 4u * (u32)n;
    }
    if (n == 16 && (op & 0xFFFF) == 0)
        n = 1;

    /* with S and no PC in a load, or with S on a store, the user bank */
    bool user = sbit && !(load && (list & 0x8000));
    u32 mode = a->cpsr & 0x1F;
    if (user)
        switch_mode(a, ARM_MODE_USR);

    u32 addr = start;
    u32 saved[16];
    memcpy(saved, a->r, sizeof saved);
    if (load) {
        if (wb && !user)
            set_reg(c, rn, after);
        for (int i = 0; i < 16; i++) {
            if (!(list & (1u << i)))
                continue;
            u32 v = rd32(a, addr);
            addr += 4;
            if (i == 15) {
                set_reg(c, 15, v);
                if (sbit) {
                    int b = bank_of(a->cpsr);
                    if (b)
                        set_cpsr(a, a->spsr_bank[b]);
                }
            } else {
                a->r[i] = v;
            }
        }
    } else {
        bool first = true;
        for (int i = 0; i < 16; i++) {
            if (!(list & (1u << i)))
                continue;
            u32 v = a->r[i];
            if (i == 15)
                v = c->pc + 12;
            else if (i == rn && !first && wb)
                v = after;
            wr32(a, addr, v);
            addr += 4;
            first = false;
        }
        if (wb && !user)
            set_reg(c, rn, after);
    }
    if (user)
        switch_mode(a, mode);
    if (a->data_abort) {
        /* the registers loaded and the base go back to what they were */
        memcpy(a->r, saved, sizeof saved);
        c->jumped = false;
        return data_abort(c);
    }
    return n + (load ? 2 : 1) + ((load && (list & 0x8000)) ? 2 : 0);
}

int arm_step(arm_t *a)
{
    if (a->fiq_line && !(a->cpsr & ARM_F)) {
        a->interrupts++;
        exception(a, ARM_MODE_FIQ, 0x1C, a->r[15] + 4);
        return 3;
    }
    if (a->irq_line && !(a->cpsr & ARM_I)) {
        a->interrupts++;
        exception(a, ARM_MODE_IRQ, 0x18, a->r[15] + 4);
        return 3;
    }

    ctx_t c = { a, a->r[15], false };
    u32 op = rd32(a, c.pc);
    a->r[15] = c.pc + 8;

    int cyc;
    if (!cond_table[op >> 28][a->cpsr >> 28]) {
        cyc = 1;
    } else {
        switch ((op >> 25) & 7) {
        case 0:
            if ((op & 0x0FC000F0) == 0x00000090)
                cyc = multiply(&c, op);
            else if ((op & 0x0FB00FF0) == 0x01000090)
                cyc = swap(&c, op);
            else if ((op & 0x0E000090) == 0x00000090)
                cyc = undefined(&c, op);      /* halfword transfers: ARMv4 */
            else if ((op & 0x01900000) == 0x01000000)
                cyc = (op & 0x0FBF0FFF) == 0x010F0000 || (op & 0x0DB0F000) == 0x0120F000 ||
                      (op & 0x0FB0FFF0) == 0x0120F000
                          ? psr_transfer(&c, op) : undefined(&c, op);
            else
                cyc = data_processing(&c, op);
            break;
        case 1:
            if ((op & 0x01900000) == 0x01000000)
                cyc = (op & 0x0DB0F000) == 0x0120F000 ? psr_transfer(&c, op) : undefined(&c, op);
            else
                cyc = data_processing(&c, op);
            break;
        case 2:
        case 3:
            cyc = single_transfer(&c, op);
            break;
        case 4:
            cyc = block_transfer(&c, op);
            break;
        case 5: {
            u32 off = (op & 0x00FFFFFF) << 2;
            if (off & 0x02000000)
                off |= 0xFC000000u;
            if (op & (1u << 24))
                a->r[14] = c.pc + 4;
            a->r[15] = c.pc + 8 + off;
            c.jumped = true;
            cyc = 3;
            break;
        }
        case 6:
            cyc = undefined(&c, op);          /* coprocessor transfers */
            break;
        default:
            if (op & (1u << 24)) {
                a->swis++;
                a->last_swi = op & 0x00FFFFFF;
                exception(a, ARM_MODE_SVC, 0x08, c.pc + 4);
                c.jumped = true;
                cyc = 3;
            } else {
                cyc = undefined(&c, op);      /* coprocessor operations */
            }
            break;
        }
    }
    if (!c.jumped)
        a->r[15] = c.pc + 4;
    if (a->soft_reset) {
        a->soft_reset = false;
        a->soft_resets++;
        exception(a, ARM_MODE_SVC, 0x00, a->r[15]);
        a->cpsr |= ARM_F;
    }
    return cyc;
}

void arm_run(arm_t *a, s64 cycles)
{
    a->cycles += cycles;
    while (a->cycles > 0) {
        int n = arm_step(a);
        a->cycles -= n;
        a->total += (u64)n;
    }
}
