/*
 * UFS replay protected memory block (RPMB), JESD220 "RPMB well known logical
 * unit".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_UFS_RPMB_H
#define HW_UFS_RPMB_H

#include "system/block-backend-common.h"

#define UFS_SECURITY_PROTOCOL_IN    0xa2
#define UFS_SECURITY_PROTOCOL_OUT   0xb5
#define UFS_RPMB_PROTOCOL           0xec

#define UFS_RPMB_KEY_LEN        32
#define UFS_RPMB_DATA_LEN       256
#define UFS_RPMB_NONCE_LEN      16
/* bRPMB_ReadWriteSize of the geometry descriptor */
#define UFS_RPMB_MAX_FRAMES     64
/* log2(UFS_RPMB_DATA_LEN), bLogicalBlockSize of the unit descriptor */
#define UFS_RPMB_BLOCK_SHIFT    8

typedef struct UfsRpmbFrame {
    uint8_t stuff[196];
    uint8_t mac[UFS_RPMB_KEY_LEN];
    /* The MAC covers everything from here on */
    uint8_t data[UFS_RPMB_DATA_LEN];
    uint8_t nonce[UFS_RPMB_NONCE_LEN];
    uint32_t write_counter;
    uint16_t address;
    uint16_t block_count;
    uint16_t result;
    uint16_t req_resp;
} UfsRpmbFrame;

QEMU_BUILD_BUG_ON(sizeof(UfsRpmbFrame) != 512);

typedef struct UfsRpmb {
    BlockBackend *blk;          /* property; NULL: contents are lost at exit */
    uint8_t *data;
    uint32_t blocks;            /* of UFS_RPMB_DATA_LEN bytes */
    uint8_t key[UFS_RPMB_KEY_LEN];
    bool key_set;
    uint32_t write_counter;
    UfsRpmbFrame response;      /* what the next read gets */
} UfsRpmb;

bool ufs_rpmb_realize(UfsRpmb *r, Error **errp);
void ufs_rpmb_unrealize(UfsRpmb *r);

/* SECURITY PROTOCOL OUT: false when the transfer length is not valid */
bool ufs_rpmb_out(UfsRpmb *r, const UfsRpmbFrame *frames, uint32_t len);
/* SECURITY PROTOCOL IN: false when the transfer length is not valid */
bool ufs_rpmb_in(UfsRpmb *r, UfsRpmbFrame *frames, uint32_t len);

#endif
