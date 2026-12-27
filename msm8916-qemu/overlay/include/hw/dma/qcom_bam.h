/*
 * Qualcomm Bus Access Manager (BAM) v1.7
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_QCOM_BAM_H
#define HW_DMA_QCOM_BAM_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_BAM "qcom-bam"
OBJECT_DECLARE_SIMPLE_TYPE(QcomBamState, QCOM_BAM)

#define QCOM_BAM_MAX_PIPES      32

#define QCOM_BAM_DESC_INT       (1 << 7)
#define QCOM_BAM_DESC_EOT       (1 << 6)

/* The peripheral behind the pipes */
typedef struct QcomBamClient {
    /* Takes data from memory; false if it cannot accept any now */
    bool (*write)(void *opaque, unsigned pipe, const uint8_t *buf,
                  uint32_t len, uint8_t flags);
    /*
     * Fills a buffer of len bytes for memory. Returns the length used, or -1
     * if there is no data yet. *eot marks the end of a transfer.
     */
    int (*read)(void *opaque, unsigned pipe, uint8_t *buf, uint32_t len,
                bool *eot);
} QcomBamClient;

typedef struct QcomBamPipe {
    uint32_t ctrl;
    uint32_t irq_stts;
    uint32_t irq_en;
    uint32_t head;          /* Next descriptor, as an offset in the FIFO */
    uint32_t tail;
    uint32_t fifo_addr;
    uint32_t fifo_size;
    uint32_t misc[4];
} QcomBamPipe;

struct QcomBamState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    const QcomBamClient *client[QCOM_BAM_MAX_PIPES];
    void *opaque[QCOM_BAM_MAX_PIPES];
    uint32_t num_pipes;
    uint32_t command_base;
    bool wide_addresses;
    bool busy;

    uint32_t ctrl;
    uint32_t threshold;
    uint32_t cnfg_bits;
    uint32_t irq_en;
    uint32_t srcs_msk[8];
    QcomBamPipe pipe[QCOM_BAM_MAX_PIPES];
};

void qcom_bam_set_client(QcomBamState *s, const QcomBamClient *client,
                         void *opaque);
/* The same for some of the pipes, when several peripherals share a BAM */
void qcom_bam_set_pipe_client(QcomBamState *s, unsigned first, unsigned count,
                              const QcomBamClient *client, void *opaque);
/* The peripheral can move data again */
void qcom_bam_kick(QcomBamState *s);

#endif
