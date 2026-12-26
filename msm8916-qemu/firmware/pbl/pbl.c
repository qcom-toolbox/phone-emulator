/*
 * Boot ROM substitute for the Snapdragon 410
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Qualcomm's boot ROM is not available, so this replaces it: it starts the
 * eMMC, finds the SBL1 partition by its type, loads the image into internal
 * memory and enters it with the same data the ROM would hand over. That
 * data's layout was derived from the Redmi 2's SBL1, which reads it.
 *
 * It does not check signatures, as on a phone whose secure boot fuses are
 * not blown, and has no USB download mode (EDL).
 */

#include <stddef.h>
#include <stdint.h>

#define SDCC            0x07824000
#define HC              (SDCC + 0x900)
#define UART            0x078b0000

#define SECTOR          512
#define RCA             2

/* Right below SBL1: a first level table, then room for second level ones */
#define PAGE_TABLE      ((uint32_t *)0x08000000)
#define PAGE_TABLE_SIZE 0x5000

static inline void w32(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint32_t r32(uint32_t a) { return *(volatile uint32_t *)a; }
static inline void w16(uint32_t a, uint16_t v) { *(volatile uint16_t *)a = v; }
static inline void w8(uint32_t a, uint8_t v) { *(volatile uint8_t *)a = v; }
static inline uint8_t r8(uint32_t a) { return *(volatile uint8_t *)a; }

/*
 * What SBL1 receives. Only the named fields are read by the Redmi 2's SBL1;
 * the others are zero because their meaning is unknown.
 */
struct media {
    uint32_t type;          /* 4: SD card, 5: eMMC */
    uint32_t unknown0;
    uint32_t controller;    /* Counted from 0 */
    uint32_t info_type;     /* 4: the fields below are valid */
    uint32_t unknown1[5];
    uint32_t card;          /* 1: SD, 2: SDHC, 5: MMC, 6: MMC above 2 GB */
    uint32_t unknown2;
    uint32_t rca;
    uint32_t sector_mode;   /* 1: addresses count sectors */
    uint32_t partition;     /* Boot area in use, 0: none */
};

struct shared {
    uint32_t unknown0[5];
    uint32_t *page_table;   /* SBL1 extends the tables in use */
    uint32_t page_table_size;
    uint32_t unknown1[4];
    struct media *media;
    uint32_t *secure;       /* 80 bytes about image authentication */
};

struct ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct phdr {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static struct media media;
static struct shared shared;
static uint32_t secure[20];
static uint8_t header[SECTOR];
static uint8_t sector[SECTOR];

void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = d;
    const uint8_t *sp = s;

    while (n--) {
        *dp++ = *sp++;
    }
    return d;
}

void *memset(void *d, int c, size_t n)
{
    uint8_t *dp = d;

    while (n--) {
        *dp++ = c;
    }
    return d;
}

static void __attribute__((noreturn)) fail(void)
{
    /* The real ROM would wait for a download over USB */
    for (;;) {
        __asm__ volatile("wfi");
    }
}

/* Command flags: response type, CRC and index checks, data */
#define R_NONE          0x00
#define R_R1            0x1a
#define R_R1B           0x1b
#define R_R2            0x09
#define R_R3            0x02
#define R_DATA          0x20

static uint32_t command(unsigned cmd, uint32_t arg, unsigned flags)
{
    while (r32(HC + 0x24) & 1) {
    }
    w32(HC + 0x30, 0xffffffff);
    w32(HC + 0x08, arg);
    w16(HC + 0x0e, cmd << 8 | flags);
    while (!(r32(HC + 0x30) & 0x8001)) {
    }
    if (r32(HC + 0x30) & 0x8000) {
        fail();
    }
    return r32(HC + 0x10);
}

static void read_sectors(uint32_t lba, uint32_t count, uint8_t *to)
{
    while (count--) {
        uint32_t *word = (uint32_t *)to;

        w16(HC + 0x04, SECTOR);
        w16(HC + 0x06, 1);
        w16(HC + 0x0c, 0x10);                   /* Read, one block */
        command(17, lba, R_R1 | R_DATA);
        while (!(r32(HC + 0x30) & 0x8020)) {
        }
        if (r32(HC + 0x30) & 0x8000) {
            fail();
        }
        for (int i = 0; i < SECTOR / 4; i++) {
            word[i] = r32(HC + 0x20);
        }
        while (!(r32(HC + 0x30) & 2)) {
        }
        to += SECTOR;
        lba++;
    }
}

static void read_bytes(uint32_t lba, uint32_t offset, uint32_t len,
                       uint8_t *to)
{
    lba += offset / SECTOR;
    offset %= SECTOR;
    while (len) {
        uint32_t n = SECTOR - offset;

        n = n > len ? len : n;
        read_sectors(lba++, 1, sector);
        memcpy(to, sector + offset, n);
        to += n;
        len -= n;
        offset = 0;
    }
}

static void start_emmc(void)
{
    w32(SDCC + 0x78, r32(SDCC + 0x78) | 1);     /* Standard host interface */
    w8(HC + 0x2f, 1);                           /* Reset */
    while (r8(HC + 0x2f) & 1) {
    }
    w8(HC + 0x29, 0x0b);                        /* 1.8 V, power on */
    w32(SDCC + 0xe4, r32(SDCC + 0xdc));
    w32(SDCC + 0xe8, 1);
    w16(HC + 0x2c, 0x8005);                     /* Slow clock on */
    w32(HC + 0x34, 0xffffffff);                 /* Report every event */

    command(0, 0, R_NONE);
    while (!(command(1, 0x40ff8080, R_R3) >> 31)) {
    }
    command(2, 0, R_R2);
    command(3, RCA << 16, R_R1);
    command(7, RCA << 16, R_R1);
    command(16, SECTOR, R_R1);
}

static uint32_t find_sbl1(void)
{
    /* DEA0BA2C-CBDD-4805-B4F9-F428251C3E98 */
    static const uint8_t type[16] = {
        0x2c, 0xba, 0xa0, 0xde, 0xdd, 0xcb, 0x05, 0x48,
        0xb4, 0xf9, 0xf4, 0x28, 0x25, 0x1c, 0x3e, 0x98,
    };
    uint32_t lba, count;

    read_sectors(1, 1, sector);
    if (*(uint32_t *)sector != 0x20494645) {    /* "EFI " */
        fail();
    }
    lba = *(uint32_t *)(sector + 72);
    count = *(uint32_t *)(sector + 80);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *entry = sector + i % 4 * 128;
        int j = 0;

        if (i % 4 == 0) {
            read_sectors(lba + i / 4, 1, sector);
        }
        while (j < 16 && entry[j] == type[j]) {
            j++;
        }
        if (j == 16) {
            return *(const uint32_t *)(entry + 32);
        }
    }
    fail();
}

/* One to one mapping of the internal memories and the peripherals */
static void start_mmu(void)
{
    for (uint32_t i = 0; i < PAGE_TABLE_SIZE / 4; i++) {
        PAGE_TABLE[i] = 0;
    }
    for (uint32_t mb = 0; mb < 0x100; mb++) {
        uint32_t attr = 0xc16;                  /* Device, no execution */

        if (mb == 0x001 || mb == 0x002 || mb == 0x086) {
            attr = 0xc0e;                       /* Cached memory */
        }
        PAGE_TABLE[mb] = mb << 20 | attr;
    }
    /*
     * SBL1 refines the mapping of its own memory page by page. It needs three
     * free second level tables, so the TCM gets its table here.
     */
    for (uint32_t page = 0; page < 256; page++) {
        PAGE_TABLE[0x1000 + page] = 0x08000000 + page * 0x1000 + 0x3e;
    }
    PAGE_TABLE[0x080] = (uint32_t)&PAGE_TABLE[0x1000] | 1;
    __asm__ volatile(
        "dsb\n\t"
        "mcr p15, 0, %1, c2, c0, 2\n\t"
        "mcr p15, 0, %0, c2, c0, 0\n\t"
        "mcr p15, 0, %2, c3, c0, 0\n\t"
        "mcr p15, 0, %1, c8, c7, 0\n\t"
        "dsb\n\tisb\n\t"
        "mrc p15, 0, r3, c1, c0, 0\n\t"
        "orr r3, r3, #1\n\t"
        "mcr p15, 0, r3, c1, c0, 0\n\t"
        "isb"
        : : "r" (PAGE_TABLE), "r" (0), "r" (1) : "r3", "memory");
}

/* Entry point in r0 and its argument in r1 */
uint64_t pbl_main(void)
{
    struct ehdr *eh = (void *)header;
    struct phdr *ph;
    uint32_t lba;

    start_mmu();
    start_emmc();
    lba = find_sbl1();
    read_sectors(lba, sizeof(header) / SECTOR, header);
    if (*(uint32_t *)eh->ident != 0x464c457f) {
        fail();
    }
    ph = (void *)(header + eh->phoff);
    for (int i = 0; i < eh->phnum; i++) {
        /* External memory does not work yet, and nothing is loaded there */
        if (ph[i].type == 1 && ph[i].paddr < 0x80000000) {
            read_bytes(lba, ph[i].offset, ph[i].filesz,
                       (uint8_t *)ph[i].paddr);
            memset((uint8_t *)ph[i].paddr + ph[i].filesz, 0,
                   ph[i].memsz - ph[i].filesz);
        }
    }

    /* SBL1 drives the controller through its older interface */
    w32(SDCC + 0x78, r32(SDCC + 0x78) & ~1u);

    media.type = 5;
    media.info_type = 4;
    media.card = 6;
    media.rca = RCA;
    media.sector_mode = 1;
    shared.page_table = PAGE_TABLE;
    shared.page_table_size = PAGE_TABLE_SIZE;
    shared.media = &media;
    shared.secure = secure;
    return (uint64_t)(uint32_t)&shared << 32 | eh->entry;
}
