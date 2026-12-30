/*
 * Virtual USB HID mouse and keyboard over Android's /dev/uhid (freestanding
 * AArch64 Linux binary, needs no libc).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Reads plain ASCII lines from stdin (immune to PTY/CRLF translation):
 *   M <buttons> <dx> <dy> <wheel> <hwheel>
 *   K <mod_hex> <k0_hex> <k1_hex> <k2_hex> <k3_hex> <k4_hex> <k5_hex>
 *   Q
 */
#include <stdint.h>

#define SYS_openat      56
#define SYS_close       57
#define SYS_read        63
#define SYS_write       64
#define SYS_exit_group  94

#define AT_FDCWD        (-100)
#define O_RDWR          2
#define O_CLOEXEC       02000000

#define UHID_DESTROY    1
#define UHID_CREATE2    11
#define UHID_INPUT2     12
#define BUS_USB         0x03

struct uhid_create2_req {
    uint8_t name[128];
    uint8_t phys[64];
    uint8_t uniq[64];
    uint16_t rd_size;
    uint16_t bus;
    uint32_t vendor;
    uint32_t product;
    uint32_t version;
    uint32_t country;
    uint8_t rd_data[4096];
} __attribute__((packed));

struct uhid_input2_req {
    uint16_t size;
    uint8_t data[4096];
} __attribute__((packed));

struct uhid_event {
    uint32_t type;
    union {
        struct uhid_create2_req create2;
        struct uhid_input2_req input2;
    } u;
} __attribute__((packed));

static long sys4(long nr, long a0, long a1, long a2, long a3)
{
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    __asm__ volatile("svc #0" : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

static void zero(void *p, unsigned n)
{
    uint8_t *b = p;
    while (n--) {
        *b++ = 0;
    }
}

static void copy(void *dst, const void *src, unsigned n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--) {
        *d++ = *s++;
    }
}

/* 5-button relative mouse with vertical and horizontal scroll wheel */
static const uint8_t mouse_rd[] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x02,       /* Usage (Mouse) */
    0xa1, 0x01,       /* Collection (Application) */
    0x09, 0x01,       /*   Usage (Pointer) */
    0xa1, 0x00,       /*   Collection (Physical) */
    0x05, 0x09,       /*     Usage Page (Buttons) */
    0x19, 0x01,       /*     Usage Minimum (1) */
    0x29, 0x05,       /*     Usage Maximum (5) */
    0x15, 0x00,       /*     Logical Minimum (0) */
    0x25, 0x01,       /*     Logical Maximum (1) */
    0x95, 0x05,       /*     Report Count (5) */
    0x75, 0x01,       /*     Report Size (1) */
    0x81, 0x02,       /*     Input (Data, Variable, Absolute) */
    0x95, 0x01,       /*     Report Count (1) */
    0x75, 0x03,       /*     Report Size (3) */
    0x81, 0x01,       /*     Input (Constant) */
    0x05, 0x01,       /*     Usage Page (Generic Desktop) */
    0x09, 0x30,       /*     Usage (X) */
    0x09, 0x31,       /*     Usage (Y) */
    0x16, 0x01, 0x80, /*     Logical Minimum (-32767) */
    0x26, 0xff, 0x7f, /*     Logical Maximum (32767) */
    0x75, 0x10,       /*     Report Size (16) */
    0x95, 0x02,       /*     Report Count (2) */
    0x81, 0x06,       /*     Input (Data, Variable, Relative) */
    0x09, 0x38,       /*     Usage (Wheel) */
    0x15, 0x81,       /*     Logical Minimum (-127) */
    0x25, 0x7f,       /*     Logical Maximum (127) */
    0x75, 0x08,       /*     Report Size (8) */
    0x95, 0x01,       /*     Report Count (1) */
    0x81, 0x06,       /*     Input (Data, Variable, Relative) */
    0x05, 0x0c,       /*     Usage Page (Consumer) */
    0x0a, 0x38, 0x02, /*     Usage (AC Pan) */
    0x15, 0x81,       /*     Logical Minimum (-127) */
    0x25, 0x7f,       /*     Logical Maximum (127) */
    0x75, 0x08,       /*     Report Size (8) */
    0x95, 0x01,       /*     Report Count (1) */
    0x81, 0x06,       /*     Input (Data, Variable, Relative) */
    0xc0,             /*   End Collection */
    0xc0,             /* End Collection */
};

/* Standard HID boot keyboard */
static const uint8_t kbd_rd[] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x06,       /* Usage (Keyboard) */
    0xa1, 0x01,       /* Collection (Application) */
    0x05, 0x07,       /*   Usage Page (Key Codes) */
    0x19, 0xe0,       /*   Usage Minimum (224) */
    0x29, 0xe7,       /*   Usage Maximum (231) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x08,       /*   Report Count (8) */
    0x81, 0x02,       /*   Input (Data, Variable, Absolute) */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x08,       /*   Report Size (8) */
    0x81, 0x01,       /*   Input (Constant) */
    0x95, 0x06,       /*   Report Count (6) */
    0x75, 0x08,       /*   Report Size (8) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0xff,       /*   Logical Maximum (255) */
    0x05, 0x07,       /*   Usage Page (Key Codes) */
    0x19, 0x00,       /*   Usage Minimum (0) */
    0x29, 0xff,       /*   Usage Maximum (255) */
    0x81, 0x00,       /*   Input (Data, Array) */
    0xc0,             /* End Collection */
};

static struct uhid_event ev;

static int uhid_open(const char *name, unsigned name_len,
                     const uint8_t *rd, uint16_t rd_size, uint32_t product)
{
    long fd = sys4(SYS_openat, AT_FDCWD, (long)"/dev/uhid",
                   O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    zero(&ev, sizeof(ev));
    ev.type = UHID_CREATE2;
    copy(ev.u.create2.name, name, name_len);
    ev.u.create2.rd_size = rd_size;
    ev.u.create2.bus = BUS_USB;
    ev.u.create2.vendor = 0x18d1;
    ev.u.create2.product = product;
    copy(ev.u.create2.rd_data, rd, rd_size);
    if (sys4(SYS_write, fd, (long)&ev, sizeof(ev), 0) < 0) {
        sys4(SYS_close, fd, 0, 0, 0);
        return -1;
    }
    return (int)fd;
}

static void uhid_input(int fd, const uint8_t *data, uint16_t size)
{
    if (fd < 0) {
        return;
    }
    zero(&ev, sizeof(ev));
    ev.type = UHID_INPUT2;
    ev.u.input2.size = size;
    copy(ev.u.input2.data, data, size);
    sys4(SYS_write, fd, (long)&ev, sizeof(ev), 0);
}

static int parse_int(const char **p, int base)
{
    const char *s = *p;
    int neg = 0, v = 0;

    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (*s == '-') {
        neg = 1;
        s++;
    }
    while (*s) {
        int d;
        if (*s >= '0' && *s <= '9') {
            d = *s - '0';
        } else if (base == 16 && *s >= 'a' && *s <= 'f') {
            d = *s - 'a' + 10;
        } else if (base == 16 && *s >= 'A' && *s <= 'F') {
            d = *s - 'A' + 10;
        } else {
            break;
        }
        v = v * base + d;
        s++;
    }
    *p = s;
    return neg ? -v : v;
}

static void handle_line(int mfd, int kfd, const char *line)
{
    const char *p = line + 1;

    if (line[0] == 'M') {
        uint8_t btn = (uint8_t)(parse_int(&p, 10) & 0x1f);
        int dx = parse_int(&p, 10);
        int dy = parse_int(&p, 10);
        int wh = parse_int(&p, 10);
        int hw = parse_int(&p, 10);
        if (dx > 32767) dx = 32767;
        if (dx < -32767) dx = -32767;
        if (dy > 32767) dy = 32767;
        if (dy < -32767) dy = -32767;
        if (wh > 127) wh = 127;
        if (wh < -127) wh = -127;
        if (hw > 127) hw = 127;
        if (hw < -127) hw = -127;
        uint8_t r[7] = {
            btn,
            (uint8_t)(dx & 0xff), (uint8_t)((dx >> 8) & 0xff),
            (uint8_t)(dy & 0xff), (uint8_t)((dy >> 8) & 0xff),
            (uint8_t)(int8_t)wh, (uint8_t)(int8_t)hw,
        };
        uhid_input(mfd, r, sizeof(r));
    } else if (line[0] == 'K') {
        uint8_t r[8] = { 0 };
        r[0] = (uint8_t)parse_int(&p, 16);
        for (int i = 0; i < 6; i++) {
            r[2 + i] = (uint8_t)parse_int(&p, 16);
        }
        uhid_input(kfd, r, sizeof(r));
    }
}

void _start(void)
{
    int mfd = uhid_open("Fairphone Emulator Mouse", 24,
                        mouse_rd, sizeof(mouse_rd), 0x4f01);
    int kfd = uhid_open("Fairphone Emulator Keyboard", 27,
                        kbd_rd, sizeof(kbd_rd), 0x4f02);
    if (mfd < 0 && kfd < 0) {
        static const char err[] = "ERR\n";
        sys4(SYS_write, 1, (long)err, 4, 0);
        sys4(SYS_exit_group, 1, 0, 0, 0);
    }
    {
        static const char ok[] = "OK\n";
        sys4(SYS_write, 1, (long)ok, 3, 0);
    }
    char buf[256], line[128];
    unsigned len = 0;
    for (;;) {
        long r = sys4(SYS_read, 0, (long)buf, sizeof(buf), 0);
        if (r <= 0) {
            break;
        }
        for (long i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {
                if (len > 0) {
                    line[len] = 0;
                    if (line[0] == 'Q') {
                        goto done;
                    }
                    handle_line(mfd, kfd, line);
                    len = 0;
                }
            } else if (len + 1 < sizeof(line)) {
                line[len++] = c;
            }
        }
    }
done:
    zero(&ev, sizeof(ev));
    ev.type = UHID_DESTROY;
    if (mfd >= 0) {
        sys4(SYS_write, mfd, (long)&ev, sizeof(ev), 0);
        sys4(SYS_close, mfd, 0, 0, 0);
    }
    if (kfd >= 0) {
        sys4(SYS_write, kfd, (long)&ev, sizeof(ev), 0);
        sys4(SYS_close, kfd, 0, 0, 0);
    }
    sys4(SYS_exit_group, 0, 0, 0, 0);
}
