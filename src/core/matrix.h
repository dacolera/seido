#ifndef SEIDO_MATRIX_H
#define SEIDO_MATRIX_H

#include "types.h"

/* The matrix engine in Madam: a 4x4 matrix at 0x600 (row by row, 0x10
 * apart), a vector at 0x640, results at 0x660, a 64-bit N at 0x680/0x684,
 * all 16.16. Writing 0x7FC starts an operation: 1 the 4x4 product, 2 the
 * 3x3 one, 3 the 3x3 one with x and y scaled by N / z (perspective), 0
 * nothing. The results are double buffered: each start first moves the
 * results of the operation before it to 0x660. */

typedef struct matrix {
    s64 result[4];
    u64 ops;
} matrix_t;

struct tdo;

void matrix_reset(matrix_t *m);
void matrix_start(struct tdo *t, u32 op);

#endif
