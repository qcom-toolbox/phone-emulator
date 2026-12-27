/*
 * Boot ROM substitute of the Fairphone 4
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef PBL_H
#define PBL_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define BLOCK_SIZE  4096

_Noreturn void hang(void);
void *memcpy(void *to, const void *from, size_t n);
void *memset(void *to, int byte, size_t n);

/* Units are numbered as in UFS commands: 0xb0 is the boot unit in use */
void ufs_start(void);
void ufs_read(unsigned lun, uint32_t block, uint32_t count, void *to);

#define SHA384_SIZE 48

typedef struct Sha384 {
    uint64_t state[8];
    uint64_t length;
    uint8_t block[128];
} Sha384;

void sha384_start(Sha384 *s);
void sha384_add(Sha384 *s, const void *data, size_t n);
void sha384_end(Sha384 *s, uint8_t *out);

#endif
