/* The matrix engine in Madam, see matrix.h. */
#include "tdo.h"
#include "hal.h"

#include <string.h>

void matrix_reset(matrix_t *m)
{
    memset(m, 0, sizeof *m);
}

static s32 reg(const tdo_t *t, u32 off)
{
    return (s32)t->madam.regs[off >> 2];
}

/* row r of the matrix times the vector, over n columns, in 16.16 */
static s64 dot(const tdo_t *t, int r, int n)
{
    s64 sum = 0;
    for (int c = 0; c < n; c++)
        sum += (s64)reg(t, 0x600 + (u32)r * 0x10 + (u32)c * 4) * reg(t, 0x640 + (u32)c * 4);
    return sum >> 16;
}

void matrix_start(tdo_t *t, u32 op)
{
    matrix_t *m = &t->matrix;
    if (op > 4)
        return;
    /* the outputs show the operation before this one */
    for (int i = 0; i < 4; i++)
        t->madam.regs[(0x660 >> 2) + i] = (u32)m->result[i];
    m->ops++;
    switch (op) {
    case 1:                                 /* 4x4 */
        for (int r = 0; r < 4; r++)
            m->result[r] = dot(t, r, 4);
        break;
    case 2:                                 /* 3x3 */
        for (int r = 0; r < 3; r++)
            m->result[r] = dot(t, r, 3);
        break;
    case 3:
    case 4: {                               /* 3x3, x and y times N / z */
        s64 z = dot(t, 2, 3);
        s64 n = (s64)((u64)t->madam.regs[0x680 >> 2] << 32 | t->madam.regs[0x684 >> 2]);
        s64 k = z ? n / z : n;
        m->result[0] = (dot(t, 0, 3) * k) >> 32;
        m->result[1] = (dot(t, 1, 3) * k) >> 32;
        m->result[2] = z;
        break;
    }
    default:                                /* 0: only moves the results out */
        break;
    }
}
