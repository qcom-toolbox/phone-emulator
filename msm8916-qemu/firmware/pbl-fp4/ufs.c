/*
 * Boot ROM substitute of the Fairphone 4: reads the UFS storage
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * One command at a time, polled. The PHY is not set up: the emulated
 * controller does not need it.
 */

#include "pbl.h"

#define UFS                 0x01d84000
#define UFS_IS              0x20
#define UFS_IS_UIC_DONE     (1u << 10)
#define UFS_HCS             0x30
#define UFS_HCS_DEVICE      (1u << 0)
#define UFS_HCE             0x34
#define UFS_UTRLBA          0x50
#define UFS_UTRLBAU         0x54
#define UFS_UTRLDBR         0x58
#define UFS_UTRLRSR         0x60
#define UFS_UICCMD          0x90
#define UFS_LINK_STARTUP    0x16

#define MAX_BLOCKS          32          /* In one command */
#define SCSI_READ_10        0x28

/* Transfer request descriptor */
struct request {
    uint32_t type;
    uint32_t reserved1;
    uint32_t status;
    uint32_t reserved3;
    uint64_t command;
    uint16_t response_words, response_offset;
    uint16_t regions, regions_offset;
};

struct command {
    uint8_t request[32];
    uint8_t response[256];
    struct {
        uint64_t address;
        uint32_t reserved;
        uint32_t last_byte;
    } regions[1];
};

static struct request request __attribute__((aligned(1024)));
static struct command command __attribute__((aligned(128)));

static uint32_t rd(uint32_t offset)
{
    return *(volatile uint32_t *)(uintptr_t)(UFS + offset);
}

static void wr(uint32_t offset, uint32_t val)
{
    __asm__ volatile("dsb sy" : : : "memory");
    *(volatile uint32_t *)(uintptr_t)(UFS + offset) = val;
}

void ufs_start(void)
{
    wr(UFS_HCE, 0);
    wr(UFS_HCE, 1);
    while (!(rd(UFS_HCE) & 1)) {
    }
    wr(UFS_UICCMD, UFS_LINK_STARTUP);
    while (!(rd(UFS_IS) & UFS_IS_UIC_DONE)) {
    }
    wr(UFS_IS, UFS_IS_UIC_DONE);
    if (!(rd(UFS_HCS) & UFS_HCS_DEVICE)) {
        hang();
    }
    wr(UFS_UTRLBA, (uintptr_t)&request);
    wr(UFS_UTRLBAU, 0);
    wr(UFS_UTRLRSR, 1);
}

static bool ufs_read_part(unsigned lun, uint32_t block, uint32_t count,
                          void *to)
{
    uint32_t size = count * BLOCK_SIZE;
    uint8_t *upiu = command.request;

    memset(&request, 0, sizeof(request));
    memset(&command, 0, sizeof(command));

    upiu[0] = 0x01;                     /* Command */
    upiu[1] = 0x40;                     /* Read */
    upiu[2] = lun;
    for (int i = 0; i < 4; i++) {
        upiu[12 + i] = size >> (24 - i * 8);
        upiu[18 + i] = block >> (24 - i * 8);
    }
    upiu[16] = SCSI_READ_10;
    upiu[23] = count >> 8;
    upiu[24] = count;

    command.regions[0].address = (uintptr_t)to;
    command.regions[0].last_byte = size - 1;

    request.type = 1u << 28 | 2u << 25; /* UFS storage, from the device */
    request.status = 0x0f;
    request.command = (uintptr_t)&command;
    request.response_words = sizeof(command.response) / 4;
    request.response_offset = offsetof(struct command, response) / 4;
    request.regions = 1;
    request.regions_offset = offsetof(struct command, regions) / 4;

    wr(UFS_UTRLDBR, 1);
    while (rd(UFS_UTRLDBR) & 1) {
    }
    __asm__ volatile("dsb sy" : : : "memory");
    return !(((volatile struct request *)&request)->status & 0xff) &&
           !command.response[6] && !command.response[7];
}

void ufs_read(unsigned lun, uint32_t block, uint32_t count, void *to)
{
    while (count) {
        uint32_t part = count < MAX_BLOCKS ? count : MAX_BLOCKS;

        /* A unit reports its reset as an error of the first command */
        if (!ufs_read_part(lun, block, part, to) &&
            !ufs_read_part(lun, block, part, to)) {
            hang();
        }
        block += part;
        count -= part;
        to = (uint8_t *)to + part * BLOCK_SIZE;
    }
}
