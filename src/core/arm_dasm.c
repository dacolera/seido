/* ARMv3 disassembler, for --trace and --dasm. */
#include "arm.h"

#include <stdio.h>

static const char *cond_name[16] = {
    "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "", "nv",
};
static const char *dp_name[16] = {
    "and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc",
    "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn",
};
static const char *shift_name[4] = { "lsl", "lsr", "asr", "ror" };

static const char *rn(int n)
{
    static const char *names[16] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc",
    };
    return names[n & 15];
}

static int shifted_reg(char *o, size_t cap, u32 op)
{
    int rm = op & 15;
    unsigned type = (op >> 5) & 3;
    if (op & 0x10)
        return snprintf(o, cap, "%s, %s %s", rn(rm), shift_name[type], rn((op >> 8) & 15));
    unsigned n = (op >> 7) & 31;
    if (n == 0 && type == 0)
        return snprintf(o, cap, "%s", rn(rm));
    if (n == 0 && type == 3)
        return snprintf(o, cap, "%s, rrx", rn(rm));
    if (n == 0)
        n = 32;
    return snprintf(o, cap, "%s, %s #%u", rn(rm), shift_name[type], n);
}

static void reglist(char *o, size_t cap, u32 list)
{
    size_t k = 0;
    k += (size_t)snprintf(o + k, cap - k, "{");
    bool first = true;
    for (int i = 0; i < 16 && k < cap; i++) {
        if (!(list & (1u << i)))
            continue;
        int j = i;
        while (j < 15 && (list & (1u << (j + 1))))
            j++;
        k += (size_t)snprintf(o + k, cap - k, "%s%s", first ? "" : ", ", rn(i));
        if (j > i + 1)
            k += (size_t)snprintf(o + k, cap - k, "-%s", rn(j));
        else if (j == i + 1)
            k += (size_t)snprintf(o + k, cap - k, ", %s", rn(j));
        i = j;
        first = false;
    }
    if (k < cap)
        snprintf(o + k, cap - k, "}");
}

void arm_dasm(u32 pc, u32 op, char *out, size_t cap)
{
    const char *cc = cond_name[op >> 28];
    char ops[96];

    if ((op & 0x0FC000F0) == 0x00000090) {
        if (op & (1u << 21))
            snprintf(out, cap, "mla%s%s %s, %s, %s, %s", cc, (op >> 20) & 1 ? "s" : "",
                     rn(op >> 16), rn(op), rn(op >> 8), rn(op >> 12));
        else
            snprintf(out, cap, "mul%s%s %s, %s, %s", cc, (op >> 20) & 1 ? "s" : "",
                     rn(op >> 16), rn(op), rn(op >> 8));
        return;
    }
    if ((op & 0x0FB00FF0) == 0x01000090) {
        snprintf(out, cap, "swp%s%s %s, %s, [%s]", cc, (op >> 22) & 1 ? "b" : "",
                 rn(op >> 12), rn(op), rn(op >> 16));
        return;
    }
    switch ((op >> 25) & 7) {
    case 0:
    case 1: {
        if ((op & 0x0E000090) == 0x00000090 && !(op & (1u << 25)))
            break;
        if ((op & 0x0FBF0FFF) == 0x010F0000) {
            snprintf(out, cap, "mrs%s %s, %s", cc, rn(op >> 12), (op >> 22) & 1 ? "spsr" : "cpsr");
            return;
        }
        if ((op & 0x0DB0F000) == 0x0120F000) {
            char f[8] = "_";
            int k = 1;
            if (op & (1u << 16)) f[k++] = 'c';
            if (op & (1u << 17)) f[k++] = 'x';
            if (op & (1u << 18)) f[k++] = 's';
            if (op & (1u << 19)) f[k++] = 'f';
            f[k] = 0;
            if (op & (1u << 25)) {
                unsigned rot = ((op >> 8) & 15) * 2;
                u32 v = rot ? ((op & 0xFF) >> rot) | ((op & 0xFF) << (32 - rot)) : (op & 0xFF);
                snprintf(out, cap, "msr%s %s%s, #0x%X", cc, (op >> 22) & 1 ? "spsr" : "cpsr", f, (unsigned)v);
            } else {
                snprintf(out, cap, "msr%s %s%s, %s", cc, (op >> 22) & 1 ? "spsr" : "cpsr", f, rn(op));
            }
            return;
        }
        unsigned opc = (op >> 21) & 15;
        bool s = (op >> 20) & 1;
        if (op & (1u << 25)) {
            unsigned rot = ((op >> 8) & 15) * 2;
            u32 v = rot ? ((op & 0xFF) >> rot) | ((op & 0xFF) << (32 - rot)) : (op & 0xFF);
            snprintf(ops, sizeof ops, "#0x%X", (unsigned)v);
        } else {
            shifted_reg(ops, sizeof ops, op);
        }
        if (opc >= 8 && opc <= 11)
            snprintf(out, cap, "%s%s%s %s, %s", dp_name[opc], cc, (op >> 12 & 15) == 15 ? "p" : "",
                     rn(op >> 16), ops);
        else if (opc == 13 || opc == 15)
            snprintf(out, cap, "%s%s%s %s, %s", dp_name[opc], cc, s ? "s" : "", rn(op >> 12), ops);
        else
            snprintf(out, cap, "%s%s%s %s, %s, %s", dp_name[opc], cc, s ? "s" : "", rn(op >> 12),
                     rn(op >> 16), ops);
        return;
    }
    case 2:
    case 3: {
        if ((op & (1u << 25)) && (op & 0x10))
            break;
        bool pre = (op >> 24) & 1, up = (op >> 23) & 1, wb = (op >> 21) & 1;
        const char *name = (op >> 20) & 1 ? "ldr" : "str";
        const char *b = (op >> 22) & 1 ? "b" : "";
        const char *t = (!pre && wb) ? "t" : "";
        char off[64];
        if (op & (1u << 25)) {
            char r[48];
            shifted_reg(r, sizeof r, op);
            snprintf(off, sizeof off, "%s%s", up ? "" : "-", r);
        } else {
            snprintf(off, sizeof off, "#%s0x%X", up ? "" : "-", (unsigned)(op & 0xFFF));
        }
        int base = (op >> 16) & 15;
        if (base == 15 && !(op & (1u << 25)) && pre) {
            u32 addr = pc + 8 + (up ? (op & 0xFFF) : -(op & 0xFFF));
            snprintf(out, cap, "%s%s%s %s, [pc, %s] ; =%08X", name, cc, b, rn(op >> 12), off, (unsigned)addr);
        } else if (pre) {
            snprintf(out, cap, "%s%s%s %s, [%s, %s]%s", name, cc, b, rn(op >> 12), rn(base), off, wb ? "!" : "");
        } else {
            snprintf(out, cap, "%s%s%s%s %s, [%s], %s", name, cc, b, t, rn(op >> 12), rn(base), off);
        }
        return;
    }
    case 4: {
        static const char *mode[4] = { "da", "ia", "db", "ib" };
        char list[96];
        reglist(list, sizeof list, op & 0xFFFF);
        snprintf(out, cap, "%s%s%s %s%s, %s%s", (op >> 20) & 1 ? "ldm" : "stm", cc,
                 mode[((op >> 23) & 1) | (((op >> 24) & 1) << 1)], rn(op >> 16),
                 (op >> 21) & 1 ? "!" : "", list, (op >> 22) & 1 ? "^" : "");
        return;
    }
    case 5: {
        u32 off = (op & 0x00FFFFFF) << 2;
        if (off & 0x02000000)
            off |= 0xFC000000u;
        snprintf(out, cap, "b%s%s 0x%08X", (op >> 24) & 1 ? "l" : "", cc, (unsigned)(pc + 8 + off));
        return;
    }
    case 7:
        if (op & (1u << 24)) {
            snprintf(out, cap, "swi%s 0x%06X", cc, (unsigned)(op & 0xFFFFFF));
            return;
        }
        break;
    default:
        break;
    }
    snprintf(out, cap, "dcd 0x%08X ; undefined", (unsigned)op);
}
