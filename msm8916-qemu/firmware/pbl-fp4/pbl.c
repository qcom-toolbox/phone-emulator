/*
 * Boot ROM substitute of the Fairphone 4 (Snapdragon 750G, SM7225)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Qualcomm's boot ROM is not available, so this replaces it. It finds the
 * XBL partition on the storage, checks the hashes in the image, loads it into
 * internal memory and enters its security part (xbl_sec) at EL3, which then
 * starts XBL.
 *
 * The data and the functions it hands over were derived from the Fairphone's
 * own XBL and xbl_sec, which use them. Names are guesses from that use.
 *
 * It does not check signatures, and tells XBL so: as on a phone whose secure
 * boot fuses are not blown. It has no USB download mode (EDL).
 */

#include "pbl.h"

/* The well known unit for the boot unit in use, which slot A or B chooses */
#define XBL_LUN         0xb0
#define MAX_SEGMENTS    32
#define HASH_SEGMENT    2       /* In bits 24 to 26 of a segment's flags */
#define HASH_VERSION    6
#define SEGMENT_KIND(flags) ((flags) >> 24 & 7)
#define PT_LOAD         1
#define ELF_32          1
#define ELF_64          2
#define EM_ARM          40
#define EM_AARCH64      183
#define MEDIA_UFS       8
/* Only for XBL's log. What the real ROM sets is not known */
#define CORE_HZ         600000000

/* Memory inside the chip, where this may load to before there is DDR */
#define INTERNAL_START  0x14690000
#define INTERNAL_END    0x14980000

typedef struct Elf {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Elf;

typedef struct Segment {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Segment;

typedef struct HashHeader {
    uint32_t reserved, version;
    uint32_t reserved2[2];
    uint32_t size, hashes_size;
    uint32_t reserved3[4];
    uint32_t metadata_size[2];
} HashHeader;

/* Results of the ROM's functions, chosen to be hard to hit by accident */
#define ROM_OK          0x02ecb770
#define ROM_CHECKED_OK  0x2ec88ff0
#define ROM_FAILED      1

#define ROM_ASK_SECURE_BOOT 0x000b0fa1

typedef uint32_t (*RomFunction)();

/* What xbl_sec needs to check images. Offsets are those it uses */
typedef struct SecureBootFunctions {
    uint64_t reserved[31];
    RomFunction start;          /* 0xf8 */
    RomFunction end;            /* 0x100 */
    RomFunction check;          /* 0x108 */
    RomFunction control;        /* 0x110 */
    uint64_t reserved118;
    RomFunction image_start;    /* 0x120 */
    RomFunction image_check;    /* 0x128 */
    RomFunction image_end;      /* 0x130 */
    uint64_t reserved138;
    uint32_t (*elf_check)(const uint8_t *);             /* 0x140 */
    uint32_t (*elf_loads)(uint32_t, const uint8_t *);   /* 0x148 */
    uint32_t (*elf_class)(const uint8_t *, uint32_t *); /* 0x150 */
    RomFunction image_check_listed;     /* 0x158 */
} SecureBootFunctions;

typedef struct HashFunctions {
    uint64_t reserved0[3];
    void *(*open)(void);        /* 0x18 */
    int (*close)(void *);       /* 0x20 */
    uint64_t reserved28[2];
    int (*set)(void *, int, int);               /* 0x38 */
    int (*add)(void *, const void *, uint64_t); /* 0x40 */
    int (*end)(void *, uint8_t *, uint64_t);    /* 0x48 */
    uint64_t reserved50[10];
} HashFunctions;

_Static_assert(sizeof(SecureBootFunctions) == 0x160, "size");
_Static_assert(sizeof(HashFunctions) == 0xa0, "size");

typedef struct XblHeaders {
    const void *elf, *segments, *hashes;
} XblHeaders;

/* The file that XBL came from. It holds UEFI too, which XBL loads later */
typedef struct XblFile {
    uint64_t reserved0;
    XblHeaders *headers;        /* 0x8 */
    uint64_t reserved10;
} XblFile;

/* What XBL receives */
typedef struct XblData {
    uint64_t reserved0[4];
    uint64_t stack_end;         /* 0x20: xbl_sec wipes the ROM's stack */
    uint32_t stack_size;
    uint32_t reserved2c;
    uint64_t reserved30[16];
    uint32_t *times;            /* 0xb0 */
    uint64_t reservedb8;
    uint32_t *clock;            /* 0xc0: Hz of this core, in the second word */
    struct XblFile *file;       /* 0xc8 */
    SecureBootFunctions *secure_boot;           /* 0xd0 */
    uint64_t reservedd8;
    void *media;                /* 0xe0 */
    void *reservede8;
    uint32_t *library;          /* 0xf0: it only checks that this is there */
    HashFunctions *hash;        /* 0xf8 */
    uint64_t reserved100[16];
} XblData;

/* What xbl_sec receives */
typedef struct SecData {
    uint64_t reserved0[17];
    void *entry;                /* 0x88 */
    void *reserved90;
    XblData *xbl;               /* 0x98 */
    uint64_t reserveda0[12];
} SecData;

typedef struct EntryData {
    uint64_t reserved[3];
    uint64_t xbl_entry;         /* 0x18 */
    uint64_t reserved20[2];
} EntryData;

/* xbl_sec wants each of these within one page of memory */
static struct {
    SecData sec __attribute__((aligned(4096)));
    XblData xbl __attribute__((aligned(4096)));
    EntryData entry;
    uint32_t info90[60];
    uint32_t clock[2];
    uint32_t media[24];
    XblFile file;
    XblHeaders headers;
    uint32_t infoe8[8];
    uint32_t library[40];
    uint32_t times[16];
    HashFunctions hash;
    SecureBootFunctions secure_boot __attribute__((aligned(4096)));
} shared;

static uint8_t header[BLOCK_SIZE] __attribute__((aligned(BLOCK_SIZE)));
/* XBL copies this many bytes of it */
static uint8_t hashes[6 * BLOCK_SIZE] __attribute__((aligned(BLOCK_SIZE)));
static uint8_t buffer[BLOCK_SIZE] __attribute__((aligned(BLOCK_SIZE)));
static Sha384 xbl_hash;
extern uint8_t stack_top[];

void *memcpy(void *to, const void *from, size_t n)
{
    uint8_t *t = to;
    const uint8_t *f = from;

    if (!(((uintptr_t)t | (uintptr_t)f) & 7)) {
        for (; n >= 8; n -= 8, t += 8, f += 8) {
            *(uint64_t *)t = *(const uint64_t *)f;
        }
    }
    while (n--) {
        *t++ = *f++;
    }
    return to;
}

void *memset(void *to, int byte, size_t n)
{
    uint8_t *t = to;

    while (n--) {
        *t++ = byte;
    }
    return to;
}

static bool equal(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;

    while (n--) {
        if (*x++ != *y++) {
            return false;
        }
    }
    return true;
}

/* Functions for xbl_sec. They run at EL3 with its stack */

static void *hash_open(void)
{
    memset(&xbl_hash, 0, sizeof(xbl_hash));
    return &xbl_hash;
}

static int hash_close(void *s)
{
    memset(s, 0, sizeof(Sha384));
    return 0;
}

/* xbl_sec asks for algorithm 3 and expects 48 bytes: SHA-384 */
static int hash_set(void *s, int algorithm, int size)
{
    (void)size;
    if (algorithm != 3) {
        return 1;
    }
    sha384_start(s);
    return 0;
}

static int hash_add(void *s, const void *data, uint64_t n)
{
    sha384_add(s, data, n);
    return 0;
}

static int hash_end(void *s, uint8_t *out, uint64_t size)
{
    if (size < SHA384_SIZE) {
        return 1;
    }
    sha384_end(s, out);
    return 0;
}

static uint32_t rom_ok(void)
{
    return ROM_OK;
}

/* Secure boot is off, so nothing should ask for these */
static uint32_t rom_missing(void)
{
    return ROM_FAILED;
}

/*
 * Checks the signature of an image. With secure boot off, any will do.
 * xbl_sec itself then compares the hashes of the image.
 */
static uint32_t rom_image_ok(void)
{
    return ROM_CHECKED_OK;
}

/* An image that is to be checked. Only what xbl_sec needs afterwards */
typedef struct Image {
    uint64_t reserved0[2];
    struct {
        const void *elf, *segments;
        const HashHeader *hashes;
    } *file;                    /* 0x10 */
    uint64_t reserved18[31];
    const uint8_t *start;       /* 0x110: header and metadata */
    uint32_t start_size;
    const uint8_t *hashes;      /* 0x120 */
    uint32_t hashes_size;
} Image;

_Static_assert(offsetof(Image, hashes_size) == 0x128, "offset");

typedef struct ImageResult {
    uint32_t reserved[125];
    uint32_t is_ok;             /* 0x1f4 */
} ImageResult;

/*
 * The same, and tells where the hashes are, of which xbl_sec keeps a copy.
 * Also in place of the check against a signed list of the hashes of images.
 */
static uint32_t rom_image_check(Image *image, ImageResult *result)
{
    const HashHeader *info = image->file ? image->file->hashes : NULL;

    result->is_ok = ROM_FAILED;
    if (!info || info->version != HASH_VERSION) {
        return ROM_FAILED;
    }
    image->start = (const uint8_t *)info;
    image->start_size = sizeof(*info) + info->metadata_size[0] +
                        info->metadata_size[1];
    image->hashes = image->start + image->start_size;
    image->hashes_size = info->hashes_size;
    result->is_ok = ROM_CHECKED_OK;
    return ROM_CHECKED_OK;
}

/* Whether this is the header of a program for an Arm processor */
static uint32_t rom_elf_check(const uint8_t *elf)
{
    static const uint8_t magic[] = { 0x7f, 'E', 'L', 'F' };
    uint16_t machine;

    if (!elf || !equal(elf, magic, sizeof(magic)) ||
        (elf[4] != ELF_32 && elf[4] != ELF_64) || elf[5] != 1) {
        return ROM_FAILED;
    }
    machine = elf[18] | elf[19] << 8;
    /* The file with XBL's settings has 64 bits and says that it is for EM_ARM */
    return machine == EM_ARM || machine == EM_AARCH64 ?
           ROM_CHECKED_OK : ROM_FAILED;
}

static uint32_t rom_elf_class(const uint8_t *elf, uint32_t *answer)
{
    uint32_t result = rom_elf_check(elf);

    if (result == ROM_CHECKED_OK) {
        *answer = elf[4];
    }
    return result;
}

/* Whether this part of an image goes to memory. The hashes do not */
static uint32_t rom_elf_loads(uint32_t class, const uint8_t *segment)
{
    const uint32_t *words = (const uint32_t *)segment;
    uint32_t flags = words[class == ELF_32 ? 6 : 1];

    return words[0] == PT_LOAD && SEGMENT_KIND(flags) != HASH_SEGMENT;
}

static uint32_t rom_control(void *context, uint32_t what, uint32_t *answer)
{
    (void)context;
    if (what == ROM_ASK_SECURE_BOOT) {
        *answer = 0;
    }
    return ROM_OK;
}

static uint32_t find_xbl(void)
{
    static const uint8_t type[16] = {
        0x2c, 0xba, 0xa0, 0xde, 0xdd, 0xcb, 0x05, 0x48,
        0xb4, 0xf9, 0xf4, 0x28, 0x25, 0x1c, 0x3e, 0x98,
    };

    ufs_read(XBL_LUN, 2, 1, header);
    for (int i = 0; i < BLOCK_SIZE; i += 128) {
        if (equal(header + i, type, sizeof(type))) {
            return *(uint32_t *)(header + i + 32);
        }
    }
    hang();
}

/* Images are not aligned to blocks */
static void read_bytes(uint32_t start, uint64_t offset, uint64_t n, uint8_t *to)
{
    while (n) {
        uint32_t block = start + offset / BLOCK_SIZE;
        uint32_t skip = offset % BLOCK_SIZE;
        uint64_t part = BLOCK_SIZE - skip < n ? BLOCK_SIZE - skip : n;

        ufs_read(XBL_LUN, block, 1, buffer);
        memcpy(to, buffer + skip, part);
        offset += part;
        to += part;
        n -= part;
    }
}

static bool internal(const Segment *s)
{
    return s->paddr >= INTERNAL_START && s->memsz <= INTERNAL_END - s->paddr;
}

/* Returns the entry of xbl_sec, and that of XBL in *entry */
static uint64_t load_xbl(uint64_t *entry)
{
    uint32_t start = find_xbl();
    const Elf *elf = (Elf *)header;
    const Segment *segments;
    const HashHeader *info = (HashHeader *)hashes;
    const uint8_t *hash = NULL;
    uint8_t is[SHA384_SIZE];
    uint64_t sec = 0;
    Sha384 s;

    ufs_read(XBL_LUN, start, 1, header);
    if (*(uint32_t *)elf->ident != 0x464c457f || elf->phnum > MAX_SEGMENTS) {
        hang();
    }
    segments = (Segment *)(header + elf->phoff);
    for (int i = 0; i < elf->phnum; i++) {
        if (SEGMENT_KIND(segments[i].flags) == HASH_SEGMENT &&
            segments[i].filesz <= sizeof(hashes)) {
            read_bytes(start, segments[i].offset, segments[i].filesz, hashes);
            hash = hashes + sizeof(*info) + info->metadata_size[0] +
                   info->metadata_size[1];
        }
    }
    if (!hash || info->hashes_size != elf->phnum * SHA384_SIZE) {
        hang();
    }
    sha384_start(&s);
    sha384_add(&s, header, elf->phoff + elf->phnum * sizeof(Segment));
    sha384_end(&s, is);
    if (!equal(is, hash, SHA384_SIZE)) {
        hang();
    }

    for (int i = 0; i < elf->phnum; i++) {
        uint8_t *to = (uint8_t *)segments[i].paddr;

        /* What belongs into DDR is loaded by XBL once DDR works */
        if (segments[i].type != PT_LOAD || !internal(&segments[i])) {
            continue;
        }
        read_bytes(start, segments[i].offset, segments[i].filesz, to);
        memset(to + segments[i].filesz, 0,
               segments[i].memsz - segments[i].filesz);
        if (segments[i].filesz) {
            sha384_start(&s);
            sha384_add(&s, to, segments[i].filesz);
            sha384_end(&s, is);
            if (!equal(is, hash + i * SHA384_SIZE, SHA384_SIZE)) {
                hang();
            }
        }
        /* xbl_sec is an image in the image, laid out as in memory */
        if (segments[i].filesz > sizeof(Elf) &&
            *(uint32_t *)to == 0x464c457f) {
            sec = ((Elf *)to)->entry;
        }
    }
    if (!sec) {
        hang();
    }
    *entry = elf->entry;
    return sec;
}

typedef struct Next {
    uint64_t entry;
    void *data;
} Next;

Next pbl_main(void)
{
    uint64_t sec;

    ufs_start();
    sec = load_xbl(&shared.entry.xbl_entry);

    shared.sec.entry = &shared.entry;
    shared.sec.reserved90 = shared.info90;
    shared.sec.xbl = &shared.xbl;
    shared.xbl.stack_end = (uintptr_t)stack_top;
    shared.xbl.stack_size = 0x4000;
    shared.xbl.times = shared.times;
    shared.xbl.clock = shared.clock;
    shared.clock[1] = CORE_HZ;
    shared.media[1] = MEDIA_UFS;
    shared.headers.elf = header;
    shared.headers.segments = header + ((const Elf *)header)->phoff;
    shared.headers.hashes = hashes;
    shared.file.headers = &shared.headers;
    shared.xbl.file = &shared.file;
    shared.xbl.secure_boot = &shared.secure_boot;
    shared.xbl.media = shared.media;
    shared.xbl.reservede8 = shared.infoe8;
    shared.xbl.library = shared.library;
    shared.xbl.hash = &shared.hash;
    shared.library[0] = 1;

    shared.hash.open = hash_open;
    shared.hash.close = hash_close;
    shared.hash.set = hash_set;
    shared.hash.add = hash_add;
    shared.hash.end = hash_end;

    shared.secure_boot.start = rom_ok;
    shared.secure_boot.end = rom_ok;
    shared.secure_boot.control = rom_control;
    shared.secure_boot.check = rom_missing;
    shared.secure_boot.image_start = rom_image_ok;
    shared.secure_boot.image_check = rom_image_check;
    shared.secure_boot.image_end = rom_image_ok;
    shared.secure_boot.image_check_listed = rom_image_check;
    shared.secure_boot.elf_check = rom_elf_check;
    shared.secure_boot.elf_loads = rom_elf_loads;
    shared.secure_boot.elf_class = rom_elf_class;

    return (Next) { sec, &shared.sec };
}
