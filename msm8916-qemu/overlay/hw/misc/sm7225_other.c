/*
 * Registers of the Qualcomm SM7225 that no other model covers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Reads return what was written last, or zero, unless a rule says otherwise.
 * Rules answer polls of the firmware; they were found by watching what it
 * waits for, not from documentation. A file can add some while searching for
 * more ("-global sm7225-other.rules=FILE"), a line for each:
 *
 *     ADDRESS OR [AND [WHEN]]     read (stored & AND) | OR,
 *                                 if all bits of WHEN are set
 *     ADDRESS random
 *
 * With "-d unimp", every different access is logged once, with its caller.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/sm7225_other.h"
#include "accel/tcg/cpu-loop.h"
#include "migration/vmstate.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"

typedef struct OtherRule {
    uint32_t addr;
    uint32_t or;
    uint32_t and;
    uint32_t when;
    uint32_t unless;
    bool random;
    bool pll;
} OtherRule;

#define CPR_STEP            40u
#define CPR_COUNT(n)        (400u + (n) * CPR_STEP * 5)

static const OtherRule other_rules[] = {
    /* Random numbers: data, and "there is some" */
    { 0x00791000, .random = true },
    { 0x00791004, 1, UINT32_MAX },
    { 0x00793000, .random = true },
    { 0x00793004, 1, UINT32_MAX },
    { 0x00791140, BIT(25), UINT32_MAX },
    /*
     * Which chip this is: 6012 is the SM6350 and SM7225, of version 1.0. It is
     * in a table of XBL, and in the name of the file with the settings for its
     * memory. Another number, in sm6350_tlmm.c, tells the two apart.
     */
    { 0x01fc8000, 0x60120100, UINT32_MAX },
    /* The clock of the memory has changed */
    { 0x09050008, 1, UINT32_MAX },
    /* PLLs of the processors: running, and the clock source has changed */
    { 0x18280000, BIT(31), UINT32_MAX, .when = 6 },
    { 0x18280084, BIT(30), UINT32_MAX },
    { 0x18284000, BIT(31), UINT32_MAX, .when = 6 },
    { 0x18284084, BIT(30), UINT32_MAX },
    { 0x18282000, BIT(31), UINT32_MAX, .when = 6 },
    { 0x18282084, BIT(30), UINT32_MAX },
    /* Of their speed controllers: a register, by its number, has its value */
    { 0x18290094, UINT32_MAX, UINT32_MAX },
    { 0x18292094, UINT32_MAX, UINT32_MAX },
    { 0x18294094, UINT32_MAX, UINT32_MAX },
    /* The speed controllers themselves: running */
    { 0x18321700, BIT(31), UINT32_MAX },
    { 0x18323700, BIT(31), UINT32_MAX },
    { 0x18325700, BIT(31), UINT32_MAX },
    { 0x18325f00, BIT(31), UINT32_MAX },
    /*
     * Audio processor: a clock that is off until bit 0 turns it on, another
     * whose new setting is in use at once, and power, on unless bit 0 is set
     * (QHEE turns it off when the processor does not answer)
     */
    { 0x03c00000, BIT(31), UINT32_MAX, .unless = BIT(0) },
    { 0x0391d000, .and = ~1 },
    { 0x03389090, BIT(31), UINT32_MAX, .unless = BIT(0) },
    { 0x03396090, BIT(31), UINT32_MAX, .unless = BIT(0) },
    { 0x0339609c, BIT(0), UINT32_MAX },
    /* Its bus and that of the compute processor have come to rest */
    { 0x01f62004, BIT(0), UINT32_MAX },
    { 0x01f74004, BIT(0), UINT32_MAX },
    /* So have those of the modem. Without this, TrustZone stops for good */
    { 0x01f63004, BIT(0), UINT32_MAX },
    { 0x01f63010, BIT(0), UINT32_MAX },
    { 0x01f64014, BIT(0), UINT32_MAX },
    { 0x01f64020, BIT(0), UINT32_MAX },
    /*
     * The modem's clock request is accepted, and its first program has been
     * started. It does not run, so Linux waits for it in vain, and turns it
     * off again. If it could not even be started, QHEE would stop for good.
     */
    { 0x01f63040, BIT(0), UINT32_MAX },
    { 0x04080408, BIT(0), UINT32_MAX },
    /*
     * Network accelerator (IPA): handled by qcom_ipa.c at 0x01e00000..0x01e84000.
     */
    /* Power of the neural network unit: on, unless bit 0 turns it off */
    { 0x09981004, BIT(31), UINT32_MAX, .unless = BIT(0) },
    /* Which cores the chip has: TrustZone only starts these */
    { 0x17e00024, 0xff, UINT32_MAX },
    /* Version of the camera, "Titan 170", and of its bus */
    { 0x0ac40000, 0x00010700, UINT32_MAX },
    { 0x0ac40004, 0x20000000, UINT32_MAX },
    /* What it has: one unit that improves pictures (IPE), not two (bit 13) */
    { 0x0ac40008, BIT(12), UINT32_MAX },
    /* Units that can say that they need much current: all of them. A guess. */
    { 0x01fed010, UINT32_MAX, UINT32_MAX },
    /* More that XBL waits for as it sets up clocks. What they are is not known */
    { 0x00ff0040, BIT(7), UINT32_MAX },
    { 0x088e7040, BIT(7), UINT32_MAX },
    { 0x03c00028, BIT(0), UINT32_MAX },
    /* PHY of the USB port: its PLL is locked, for UEFI */
    { 0x088e32a0, BIT(0), UINT32_MAX },
    /* PLLs of the part that is always on: running */
    { 0x0c2a0000, BIT(31), UINT32_MAX, .when = BIT(2) },
    { 0x0c2a1000, BIT(31), UINT32_MAX, .when = BIT(2) },
    /* Its clock generators, from a table in XBL: bit 0 is "take the settings" */
    { 0x0c2a204c, .and = ~1 },
    { 0x0c2a2090, .and = ~1 },
    { 0x0c2a20d0, .and = ~1 },
    { 0x0c2a2258, .and = ~1 },
    { 0x0c2a2298, .and = ~1 },
    { 0x0c2a22e8, .and = ~1 },
    /*
     * Watchdog of the part that is always on: bit 31 is "setting taken" for
     * TrustZone, which waits for it.
     */
    { 0x0c23000c, BIT(31), UINT32_MAX },
    { 0x0c230010, BIT(31), UINT32_MAX },
    /*
     * Unit that asks for voltages. The firmware of the always-on processor
     * only takes version 2 and later.
     */
    { 0x0b9ed000, 0x00020000, UINT32_MAX },
    /* Another unit for the memory that it starts at 0x0bbe7000: running */
    { 0x0bbf1704, 1, UINT32_MAX },
    /*
     * Fuses with what was measured of the processors when the chip was made:
     * what an oscillator has to count for each of their speeds, as twelve
     * bits, and the step from the speed before, as eight bits in units of 5.
     * The first are the four speeds of the fast processors, then of the slow
     * ones, then five of the cache between them. TrustZone stops without them.
     * The values are made up; they differ in each phone, and nothing here
     * depends on the voltage that comes of them.
     */
    { 0x0078429c, CPR_COUNT(3) << 20, UINT32_MAX },
    { 0x007842a0, (CPR_COUNT(0) & 0xffu) << 24 | CPR_COUNT(1) << 12 |
                  CPR_COUNT(2), UINT32_MAX },
    { 0x007842a4, CPR_STEP << 20 | CPR_STEP << 12 | CPR_STEP << 4 |
                  CPR_COUNT(0) >> 8, UINT32_MAX },
    { 0x007842a8, (CPR_COUNT(3) & 0xfu) << 28, UINT32_MAX },
    { 0x007842ac, CPR_COUNT(1) << 20 | CPR_COUNT(2) << 8 | CPR_COUNT(3) >> 4,
                  UINT32_MAX },
    { 0x007842b0, (CPR_STEP & 0xfu) << 28 | CPR_STEP << 20 |
                  CPR_STEP << 12 | CPR_COUNT(0), UINT32_MAX },
    { 0x007842b4, CPR_STEP >> 4, UINT32_MAX },
    { 0x007842b8, (CPR_COUNT(3) & 0xffu) << 24 | CPR_COUNT(4) << 12,
                  UINT32_MAX },
    { 0x007842bc, (CPR_STEP & 0xfu) << 28 | CPR_COUNT(1) << 16 |
                  CPR_COUNT(2) << 4 | CPR_COUNT(3) >> 8, UINT32_MAX },
    { 0x007842c0, CPR_STEP << 12 | CPR_STEP << 4 | CPR_STEP >> 4, UINT32_MAX },
    { 0x007842c4, CPR_COUNT(0) << 20, UINT32_MAX },
    { 0x007842c8, CPR_STEP, UINT32_MAX },
};

/*
 * Fuses that lock the phone to its maker: programs must be signed (bit 5), by
 * a chain that ends in the certificate with the SHA-384 below (bit 4). It is
 * the one all programs of a Fairphone 4 come with. Without these fuses
 * TrustZone expects a certificate of Qualcomm's and loads none of them. The
 * numbers of maker and model are in the programs, too.
 */
#define FUSES_SECURE_BOOT   0x0078607c
#define FUSES_SECURE_BOOT_ON (BIT(5) | BIT(4))
#define FUSES_MODEL         0x00786138
#define FUSES_MODEL_VALUE   (0x21 << 16 | 1)
#define FUSES_MAKER         0x00786190
static const uint8_t maker_hash[] = {
    0x1c, 0x3d, 0x8d, 0x7e, 0xa2, 0x4e, 0x43, 0x5d,
    0x7b, 0x54, 0x0e, 0x0f, 0xfb, 0x34, 0xaa, 0x4b,
    0xd5, 0x74, 0x21, 0xc5, 0xf3, 0x57, 0x0e, 0xef,
    0x54, 0xf3, 0x54, 0x61, 0x09, 0x53, 0xa2, 0x4c,
    0x8e, 0x19, 0x30, 0xb5, 0x7c, 0xc9, 0x34, 0x9e,
    0xda, 0xec, 0xa2, 0x46, 0x66, 0x71, 0xc2, 0x7f,
};

/*
 * More of a phone that left the factory. TrustZone wants all of these, or it
 * takes the phone for one of a developer: UEFI and the bootloader then let
 * anyone unlock it. The first is asked for with a write to the register before
 * it, which has no effect here. The second is a bit for each kind of program;
 * TrustZone looks for any. What the bits of the third are is not known.
 */
#define FUSES_MAKER_KEY     0x00782064  /* It can use the key in the chip */
#define FUSES_MAKER_KEY_SET BIT(23)
#define FUSES_SIGNED        0x007844d8
#define FUSES_SIGNED_ON     BIT(5)
#define FUSES_PRODUCTION    0x0078208c
#define FUSES_PRODUCTION_ON (BIT(4) | BIT(1))

/*
 * Fuses that software blows: it writes a row at its first address, and reads it
 * back there and at a second one, after error correction. A bit that is 1 stays
 * so. TrustZone does that once, when it has put a key into the protected memory
 * of the storage (RPMB). Fuses are not kept in a file; this one follows from
 * whether that memory has a key as the phone is switched on.
 */
#define FUSES_RAW           0x00780000
#define FUSES_RAW_SIZE      0x800
#define FUSES_CORRECTED     0x00784000
#define FUSES_RPMB_KEY      0x228
#define FUSES_RPMB_KEY_SET  BIT(24)

/*
 * Sequencers for the sleep of parts of the chip, which do not run here. The
 * firmware of the always-on processor checks that its settings fit: channels
 * in bits 12 to 15, and words of four steps from bit 16. UEFI stops unless bits
 * 5 to 7 are 4 and bits 8 to 11 are 3 or more. The sizes are guesses.
 */
#define PDC_BASE(n)         (0x0b200000 + (n) * 0x10000)
#define PDC_COUNT           16
#define PDC_CHANNELS        0x1004
#define PDC_CHANNELS_VALUE  (4 << 12 | 4 << 8 | 4 << 5)
#define PDC_STEPS           0x1008
#define PDC_STEPS_VALUE     (64 << 16)

/*
 * Clock controllers of the display, the camera, the graphics processor and the
 * video unit. As in the global one, all clocks, PLLs and power domains follow
 * at once, and none drives anything. Offsets as in Linux: dispcc-sm6350.c,
 * camcc-sm6350.c, gpucc-sm6350.c and videocc-sm6350.c in drivers/clk/qcom.
 */
#define CLOCK_PLL_ON        BIT(2)      /* Out of reset */
#define CLOCK_PLL_LOCKED    (BIT(31) | BIT(30))
#define CLOCK_PLL_UPDATE    BIT(22)     /* Take over another rate */
#define CLOCK_PLL_UPDATED   BIT(29)
#define CLOCK_UPDATE        1u
#define CLOCK_ENABLE        BIT(0)
#define CLOCK_OFF           BIT(31)
#define DOMAIN_OFF          BIT(0)
#define DOMAIN_ON           BIT(31)

static const uint32_t dispcc_plls[] = {
    0x0000,
};
static const uint32_t dispcc_domains[] = {
    0x1004,
};
static const uint32_t dispcc_gates[] = {
    0x100c, 0x1010, 0x1018, 0x1020, 0x1028, 0x102c, 0x1030, 0x1034,
    0x1038, 0x103c, 0x1040, 0x1044, 0x1048, 0x104c, 0x2004, 0x2008,
    0x200c, 0x5004, 0x5008,
};
static const uint32_t dispcc_sources[] = {
    0x1064, 0x107c, 0x1094, 0x10ac, 0x10c4, 0x10e0, 0x10f8, 0x1114,
    0x112c, 0x1144, 0x115c,
};

static const uint32_t camcc_plls[] = {
    0x0000, 0x1000, 0x2000, 0x3000,
};
static const uint32_t camcc_domains[] = {
    0x06004, 0x07004, 0x09004, 0x0a004, 0x0b004, 0x14004,
};
static const uint32_t camcc_gates[] = {
    0x0401c, 0x0403c, 0x0405c, 0x0407c, 0x0409c, 0x0501c, 0x05020,
    0x05040, 0x05044, 0x05064, 0x05068, 0x05088, 0x0508c, 0x06028,
    0x06038, 0x06054, 0x06070, 0x07028, 0x07038, 0x0703c, 0x07040,
    0x09028, 0x09038, 0x09054, 0x0907c, 0x09080, 0x0a028, 0x0a030,
    0x0a04c, 0x0a054, 0x0a058, 0x0b024, 0x0b02c, 0x0b048, 0x0b050,
    0x0b054, 0x0c01c, 0x0c03c, 0x0c044, 0x0d01c, 0x0e00c, 0x0e02c,
    0x0e034, 0x0f01c, 0x1001c, 0x1101c, 0x12004, 0x13004, 0x1400c,
    0x14010,
};
static const uint32_t camcc_sources[] = {
    0x04004, 0x04024, 0x04044, 0x04064, 0x04084, 0x05004, 0x05028,
    0x0504c, 0x05070, 0x06010, 0x0603c, 0x06058, 0x07010, 0x09010,
    0x0903c, 0x09064, 0x0a010, 0x0a034, 0x0b00c, 0x0b030, 0x0c004,
    0x0c024, 0x0d004, 0x0e014, 0x0f004, 0x10004, 0x11004,
};

static const uint32_t gpucc_plls[] = {
    0x0000, 0x0100,
};
/* The second one is not in Linux. TrustZone uses it. */
static const uint32_t gpucc_domains[] = {
    0x100c, 0x2004, 0x106c,
};
static const uint32_t gpucc_gates[] = {
    0x1004, 0x1054, 0x1058, 0x1060, 0x1064, 0x1078, 0x107c, 0x108c,
    0x1098, 0x109c, 0x10a4, 0x10a8, 0x1164, 0x1168,
};
static const uint32_t gpucc_sources[] = {
    0x101c, 0x1120,
};

static const uint32_t videocc_plls[] = {
    0x0000,
};
static const uint32_t videocc_domains[] = {
    0x2004, 0x3004,
};
static const uint32_t videocc_gates[] = {
    0x2014, 0x3010, 0x5004, 0x7034, 0x8004, 0x800c, 0x801c,
};
static const uint32_t videocc_sources[] = {
    0x1000, 0x701c,
};

#define CLOCK_LIST(name) name, ARRAY_SIZE(name)
#define CLOCK_CONTROLLER(base, name) \
    { base, CLOCK_LIST(name ## _plls), CLOCK_LIST(name ## _domains), \
      CLOCK_LIST(name ## _gates), CLOCK_LIST(name ## _sources) }

static const struct {
    uint32_t base;
    const uint32_t *plls;
    size_t num_plls;
    const uint32_t *domains;
    size_t num_domains;
    const uint32_t *gates;
    size_t num_gates;
    const uint32_t *sources;
    size_t num_sources;
} clock_controllers[] = {
    CLOCK_CONTROLLER(0x0af00000, dispcc),
    CLOCK_CONTROLLER(0x0ad00000, camcc),
    CLOCK_CONTROLLER(0x03d90000, gpucc),
    CLOCK_CONTROLLER(0x0aaf0000, videocc),
};

/* Temperature sensors, 16 in each of two units. All measure the same. */
#define SENSORS_BASE(n)     (0x0c263000 + (n) * 0x2000)
#define SENSORS_UNITS       2
#define SENSORS_COUNT       16
#define SENSORS_VALUE(n)    (0xa0 + (n) * 4)
#define SENSORS_VALID       BIT(21)
#define SENSORS_TENTHS      300     /* Of a degree Celsius */
#define SENSORS_READY       0xe4
#define SENSORS_READY_ALL   (BIT(3) | BIT(0))

/*
 * Units that protect registers and memory from other parts of the chip (XPU).
 * They can be set up, and what is set reads back, but they stop nothing.
 */
#define XPU_IDR0            0x3f8   /* Kind, and number of partitions - 1 */
#define XPU_IDR0_REGISTERS  1
#define XPU_IDR0_MEMORY     2
#define XPU_MAX_COUNT       256     /* A guess; fewer where the next unit is */
#define XPU_IDR0_COUNT(n)   (((n) - 1) << 16)
#define XPU_IDR1            0x3f4   /* Highest and lowest address bits */
#define XPU_IDR1_MEMORY     (35u << 8 | 12)
#define XPU_WINDOW          0x830
#define XPU_PRESENT         0x900   /* A bit for each partition */
#define XPU_PARTITIONS      0x1000
#define XPU_PARTITION_SIZE  0x80
#define XPU_UPDATE          0x08
#define XPU_UPDATE_STORE    1
#define XPU_UPDATE_LOAD     2
#define XPU_LIMITS          0x30
#define XPU_LIMITS_SIZE     0x10
/*
 * Start and end of partitions that are not in use. The firmware takes one for
 * free if both are the same and not 0; that they start like this is a guess.
 */
#define XPU_LIMIT_UNUSED    0xffffff000ULL

/*
 * Units that say for whom a part of the chip reads and writes memory (VMIDMT):
 * a table from the number of a stream to a virtual machine. As with those
 * above, what is set reads back and has no effect. Their registers look like
 * those of an SMMU. The number of streams is the most that fits in the tables.
 */
#define VMIDMT_IDR0         0x20
#define VMIDMT_IDR0_VALUE   (7 << 9 | 128)  /* Bits, and number of entries */
#define VMIDMT_IDR1         0x24
#define VMIDMT_IDR1_VALUE   (7 << 8)

static const uint32_t vmidmt_bases[] = {
    0x008c6000, 0x009c6000, 0x01dc0000, 0x01e30000, 0x0327d000, 0x032bd000,
    0x03372000, 0x06049000, 0x06088000, 0x0b0c0000,
};

/* Which is of which kind is in tables of XBL and of TrustZone */
static const uint32_t xpu_registers[] = {
    0x000f0000, 0x002f0000, 0x00614000, 0x0061a000, 0x0078e000, 0x007cc000,
    0x00800000, 0x00900000, 0x01080000, 0x01d94000, 0x01dc1000, 0x01e00000,
    0x01f00000, 0x01f80000, 0x03700000, 0x06086000, 0x0ac60000, 0x0aec8000,
    0x0f000000,
};

static const uint32_t xpu_memory[] = {
    0x003fe000, 0x004fe000, 0x00616000, 0x0061c000, 0x010bc000, 0x01520000,
    0x01522000, 0x01524000, 0x0327e000, 0x032be000, 0x03374000, 0x03520000,
    0x03690000, 0x03c20000, 0x090b4000, 0x090e0000, 0x09102000, 0x09228000,
    0x09628000, 0x096c4000, 0x096d0000, 0x0c290000, 0x0c430000, 0x0eff0000,
    0x14400000, 0x14402000, 0x14404000, 0x14406000,
};

static unsigned xpu_count(uint32_t base)
{
    uint32_t end = base + XPU_PARTITIONS + XPU_MAX_COUNT * XPU_PARTITION_SIZE;

    for (int i = 0; i < ARRAY_SIZE(xpu_registers); i++) {
        if (xpu_registers[i] > base) {
            end = MIN(end, xpu_registers[i]);
        }
    }
    for (int i = 0; i < ARRAY_SIZE(xpu_memory); i++) {
        if (xpu_memory[i] > base) {
            end = MIN(end, xpu_memory[i]);
        }
    }
    return (end - base - XPU_PARTITIONS) / XPU_PARTITION_SIZE;
}

static void other_log(Sm7225OtherState *s, const char *what, uint32_t addr,
                      uint32_t val, unsigned size)
{
    uint64_t data[4];           /* More words than any target has */
    uint64_t pc = 0;
    uint64_t *key;

    if (!qemu_loglevel_mask(LOG_UNIMP)) {
        return;
    }
    if (current_cpu) {
        /*
         * Only look. If the state were restored, the program counter would
         * move, and what is left of the translation would skip instructions.
         */
        pc = current_cpu->cc->get_pc(current_cpu);
        if (cpu_unwind_state_data(current_cpu, current_cpu->mem_io_pc, data)) {
            pc = data[0] < 4096 ? (pc & ~4095ull) | data[0] : data[0];
        }
    }
    key = g_new(uint64_t, 1);
    *key = (pc << 32 ^ addr ^ (uint64_t)val << 20 ^ (uint64_t)size << 61) +
           what[0];
    if (g_hash_table_add(s->seen, key)) {
        qemu_log("other: %s%u 0x%08x 0x%08x pc 0x%" PRIx64 "\n", what,
                 size * 8, addr, val, pc);
    }
}

static uint32_t other_stored(Sm7225OtherState *s, uint32_t addr)
{
    return GPOINTER_TO_UINT(
        g_hash_table_lookup(s->regs, GUINT_TO_POINTER(addr)));
}

static void other_store(Sm7225OtherState *s, uint32_t addr, uint32_t val)
{
    g_hash_table_insert(s->regs, GUINT_TO_POINTER(addr), GUINT_TO_POINTER(val));
}

/* Counts at 32.768 kHz since power on, also while the phone sleeps */
#define SLEEP_COUNTER       0x0c221000
#define SLEEP_COUNTER_HZ    32768

static uint32_t other_word(Sm7225OtherState *s, uint32_t addr)
{
    uint32_t val = other_stored(s, addr);
    const OtherRule *rule = g_hash_table_lookup(s->rules,
                                                GUINT_TO_POINTER(addr));

    if (rule) {
        if (val & rule->unless) {
            val &= ~rule->or;
        } else if (rule->random) {
            qemu_guest_getrandom_nofail(&val, sizeof(val));
        } else if ((val & rule->when) == rule->when) {
            val = (val & rule->and) | rule->or;
        }
        if (rule->pll && (val & CLOCK_PLL_UPDATE)) {
            val |= CLOCK_PLL_UPDATED;
        }
    }
    return val | GPOINTER_TO_UINT(g_hash_table_lookup(s->fuses,
                                                      GUINT_TO_POINTER(addr)));
}

static void other_blow_fuse(Sm7225OtherState *s, uint32_t row, uint32_t val)
{
    val |= GPOINTER_TO_UINT(
        g_hash_table_lookup(s->fuses, GUINT_TO_POINTER(FUSES_RAW + row)));
    g_hash_table_insert(s->fuses, GUINT_TO_POINTER(FUSES_RAW + row),
                        GUINT_TO_POINTER(val));
    g_hash_table_insert(s->fuses, GUINT_TO_POINTER(FUSES_CORRECTED + row),
                        GUINT_TO_POINTER(val));
}

/* The limits of a partition are written in a window, then moved into place */
static void xpu_update(Sm7225OtherState *s, uint32_t addr, uint32_t val)
{
    if ((addr & (XPU_PARTITION_SIZE - 1)) != XPU_UPDATE) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(xpu_memory); i++) {
        uint32_t limits = addr - XPU_UPDATE + XPU_LIMITS;
        uint32_t window = xpu_memory[i] + XPU_WINDOW;

        if (addr < xpu_memory[i] + XPU_PARTITIONS ||
            addr >= xpu_memory[i] + XPU_PARTITIONS +
                    xpu_count(xpu_memory[i]) * XPU_PARTITION_SIZE) {
            continue;
        }
        for (int j = 0; j < XPU_LIMITS_SIZE; j += 4) {
            if (val == XPU_UPDATE_STORE) {
                other_store(s, limits + j, other_stored(s, window + j));
            } else if (val == XPU_UPDATE_LOAD) {
                other_store(s, window + j, other_stored(s, limits + j));
            }
        }
    }
}

/*
 * The two channels of the memory controller, and one more place that reaches
 * both. XBL puts commands for the memory chips in slots and starts them; of
 * these, only reads of a mode register and the start of the oscillator that
 * tells the delay inside of the chips have an effect. The chips are two ranks
 * of LPDDR4X that need no training: RAM works from the start, also if nothing
 * sets it up. Commands are as XBL uses them, mode registers as in JESD209-4.
 */
#define MEMORY_COMMAND      0x5700  /* The first of the slots */
#define MEMORY_WAIT         0x5704  /* After it, in cycles of 19.2 MHz */
#define MEMORY_IS_READ(cmd) (extract32(cmd, 0, 10) == 0x070)
#define MEMORY_IS_OSCILLATOR(cmd) (extract32(cmd, 0, 10) == 0x094)
#define MEMORY_REGISTER(cmd) extract32(cmd, 16, 8)
#define MEMORY_SLOTS        0x5800
#define MEMORY_START        0x5804
#define MEMORY_RESULT       0x5844  /* Of a rank, and then of the other */

#define MEMORY_UPDATE       0x4000  /* Two registers with a bit to start */

/* Parts of the controller, each with a bit to start that clears itself */
static const uint32_t memory_updates[] = {
    0x09660020, 0x09661020, 0x09662020, 0x09663020, 0x09665020, 0x09666020,
};

#define MEMORY_PHY(n)       (0x09180000 + (n) * 0x1000)
#define MEMORY_NUM_PHYS     8
/*
 * Strength found for the pins to pull up and to pull down, from 0 to 31. It
 * depends on the chip; XBL takes any.
 */
#define MEMORY_PHY_PINS     0x094
/*
 * XBL makes the clock be high for half of the time: it raises a coarse and a
 * fine setting until a detector counts anything. One coarse step is as much as
 * six fine ones. Where that is depends on the chip; here it is one place.
 */
#define MEMORY_PHY_DUTY     0x0e0
#define MEMORY_DUTY(val)    (extract32(val, 0, 5) * 6 + extract32(val, 5, 5))
#define MEMORY_DUTY_HALF    (8 * 6 + 3)
#define MEMORY_PHY_IS_HIGH  0x258
#define MEMORY_PHY_LOCKED   0x0c8
#define MEMORY_PHY_READY    0x27c

static const uint32_t memory_controllers[] = {
    0x09260000, 0x092e0000, 0x09660000,
};

/*
 * The oscillator counts once in twice the delay from strobe to data. It runs
 * for a number of memory clocks; XBL waits as long, and one cycle more. The
 * wait is taken for the time, as the model does not know the memory clock.
 */
#define MEMORY_DELAY_PS     400
#define MEMORY_CYCLE_PS     52083

static uint32_t memory_oscillator(uint32_t wait)
{
    wait = extract32(wait, 0, 16);
    return wait ? MIN((wait - 1) * MEMORY_CYCLE_PS / (2 * MEMORY_DELAY_PS),
                      UINT16_MAX) : 0;
}

static uint32_t memory_mode_register(Sm7225OtherState *s, unsigned mr)
{
    /* Bytes of a rank of a channel, by their number in mode register 8 */
    static const uint64_t densities[] = {
        256 * MiB, 384 * MiB, 512 * MiB, 768 * MiB, 1 * GiB, 1536 * MiB,
        2 * GiB,
    };
    unsigned density = 0;

    switch (mr) {
    case 4:
        return 3;       /* Refresh at the normal rate: it is not hot */
    case 5:
        return 1;       /* Samsung; any maker would do */
    case 8:
        while (density + 1 < ARRAY_SIZE(densities) &&
               densities[density + 1] * 4 <= s->ram_size) {
            density++;
        }
        return density << 2;
    case 18:
        return s->oscillator & 0xff;
    case 19:
        return s->oscillator >> 8;
    case 24:
        return BIT(3);  /* Rows can be opened as often as one likes */
    }
    return 0;
}

/*
 * Encrypted window into RAM, for TrustZone. The machine has memory of its own
 * there, so nothing encrypted shows up in RAM.
 */
#define PIMEM_CONTROL       0x00610078  /* One for each part */
#define PIMEM_CONTROL_ON    BIT(1)
#define PIMEM_STATUS        0x00610098
#define PIMEM_PARTS         4
#define PIMEM_STATUS_ON     BIT(0)
#define PIMEM_STATUS_READY  BIT(2)
#define PIMEM_START         0x0061002c  /* Of what it takes of RAM */
#define PIMEM_END           0x00610034  /* Last byte; from the hardware */
#define PIMEM_SIZES         0x00610058  /* Of its parts */

/* It needs more than what it holds, for checks. How much more is a guess */
static uint32_t pimem_end(Sm7225OtherState *s)
{
    uint32_t size = 0;

    for (int i = 0; i < PIMEM_PARTS; i++) {
        size += other_stored(s, PIMEM_SIZES + i * 4) & 0x7f00000;
    }
    return other_stored(s, PIMEM_START) + size + size / 4 - 1;
}

static bool memory_phy_read(Sm7225OtherState *s, uint32_t addr, uint32_t *val)
{
    uint32_t phy = addr & ~0xfff;

    if (phy < MEMORY_PHY(0) || phy >= MEMORY_PHY(MEMORY_NUM_PHYS) ||
        addr - phy != MEMORY_PHY_IS_HIGH) {
        return false;
    }
    *val = MEMORY_DUTY(other_stored(s, phy + MEMORY_PHY_DUTY)) >=
           MEMORY_DUTY_HALF;
    return true;
}

static void memory_start(Sm7225OtherState *s, uint32_t addr)
{
    for (int i = 0; i < ARRAY_SIZE(memory_controllers); i++) {
        uint32_t base = memory_controllers[i], cmd;

        if (addr != base + MEMORY_START) {
            continue;
        }
        cmd = other_stored(s, base + MEMORY_COMMAND);
        if (!(other_stored(s, base + MEMORY_SLOTS) & 1)) {
            /* The first slot is not in use */
        } else if (MEMORY_IS_OSCILLATOR(cmd)) {
            s->oscillator = memory_oscillator(other_stored(s,
                                                           base + MEMORY_WAIT));
        } else if (MEMORY_IS_READ(cmd)) {
            uint32_t val = memory_mode_register(s, MEMORY_REGISTER(cmd));

            /* Both bytes of a channel, as both have a chip */
            val |= val << 8;
            other_store(s, base + MEMORY_RESULT, val);
            other_store(s, base + MEMORY_RESULT + 4, val);
        }
        other_store(s, addr, 0);
    }
}

/*
 * Unit that changes the clock of the memory for the always-on processor, which
 * writes the steps to take and waits for the interrupt. Here nothing depends
 * on that clock, so it is done at once.
 */
#define MEMORY_CLOCK_START  0x0bde022c
#define MEMORY_CLOCK_START_NOW BIT(9)
#define MEMORY_CLOCK_STATUS 0x0bde070c
#define MEMORY_CLOCK_DONE   BIT(14)
#define MEMORY_CLOCK_CLEAR  0x0bde0714

static void memory_clock_write(Sm7225OtherState *s, uint32_t addr, uint32_t val)
{
    uint32_t status = other_stored(s, MEMORY_CLOCK_STATUS);

    if (addr == MEMORY_CLOCK_START && (val & MEMORY_CLOCK_START_NOW)) {
        status |= MEMORY_CLOCK_DONE;
    } else if (addr == MEMORY_CLOCK_CLEAR) {
        status &= ~val;
    } else {
        return;
    }
    other_store(s, MEMORY_CLOCK_STATUS, status);
    qemu_set_irq(s->memory_done, (status & MEMORY_CLOCK_DONE) != 0);
}

/* XBL's security part clears this to let the always-on processor run */
#define AOP_RESET           0x0c2f002c
/* TrustZone polls this right after starting the modem's first program */
#define MODEM_BOOT_STATUS   0x04080408

/*
 * The cores. TrustZone starts the others like the hardware would: it says
 * where they begin (a quarter of the address), and gives them power in steps.
 * Only the last step counts here.
 */
#define CORE_VECTOR         0x17e00014
#define CORE_POWER(n)       (0x18000020 + (n) * 0x10000)
#define CORE_POWER_UP       BIT(14)

uint64_t sm7225_other_core_vector(Sm7225OtherState *s)
{
    return (other_stored(s, CORE_VECTOR) |
            (uint64_t)other_stored(s, CORE_VECTOR + 4) << 32) << 2;
}

static void core_power(Sm7225OtherState *s, uint32_t addr, uint32_t val)
{
    for (int i = 0; i < SM7225_NUM_CORES; i++) {
        if (addr == CORE_POWER(i)) {
            qemu_set_irq(s->core_on[i], !!(val & CORE_POWER_UP));
        }
    }
}

static uint64_t other_read(void *opaque, hwaddr addr, unsigned size)
{
    Sm7225OtherState *s = opaque;
    uint32_t val;

    if ((addr & ~3) == SLEEP_COUNTER) {
        val = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                       SLEEP_COUNTER_HZ, NANOSECONDS_PER_SECOND);
        return extract32(val, (addr & 3) * 8, size * 8);
    }
    if (addr >= PIMEM_STATUS && addr < PIMEM_STATUS + PIMEM_PARTS * 4) {
        val = PIMEM_STATUS_READY;
        if (other_stored(s, (addr & ~3) - PIMEM_STATUS + PIMEM_CONTROL) &
            PIMEM_CONTROL_ON) {
            val |= PIMEM_STATUS_ON;
        }
    } else if ((addr & ~3) == PIMEM_END) {
        val = pimem_end(s);
    } else if (!memory_phy_read(s, addr & ~3, &val)) {
        val = other_word(s, addr & ~3);
    }
    if ((addr & ~3) == MODEM_BOOT_STATUS) {
        qemu_irq_pulse(s->modem_start);
    }
    val = extract32(val, (addr & 3) * 8, size * 8);

    other_log(s, "read", addr, val, size);
    return val;
}

static void other_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sm7225OtherState *s = opaque;
    uint32_t word = addr & ~3;

    other_log(s, "write", addr, val, size);
    if (addr >= FUSES_RAW && addr < FUSES_RAW + FUSES_RAW_SIZE) {
        other_blow_fuse(s, word - FUSES_RAW, val << (addr & 3) * 8);
        return;
    }
    val = deposit32(other_stored(s, word), (addr & 3) * 8, size * 8, val);
    other_store(s, word, val);
    xpu_update(s, word, val);
    memory_start(s, word);
    memory_clock_write(s, word, val);
    core_power(s, word, val);
    if (word == AOP_RESET) {
        qemu_set_irq(s->aop_start, !(val & 1));
    }
}

static const MemoryRegionOps other_ops = {
    .read = other_read,
    .write = other_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void other_add_rule(Sm7225OtherState *s, const OtherRule *rule)
{
    g_hash_table_insert(s->rules, GUINT_TO_POINTER(rule->addr),
                        g_memdup2(rule, sizeof(*rule)));
}

static void other_add_clocks(Sm7225OtherState *s, int n)
{
    typeof(&clock_controllers[0]) c = &clock_controllers[n];

    for (int i = 0; i < c->num_plls; i++) {
        other_add_rule(s, &(OtherRule) { c->base + c->plls[i],
                                         CLOCK_PLL_LOCKED, UINT32_MAX,
                                         .when = CLOCK_PLL_ON, .pll = true });
    }
    for (int i = 0; i < c->num_domains; i++) {
        other_add_rule(s, &(OtherRule) { c->base + c->domains[i], DOMAIN_ON,
                                         UINT32_MAX, .unless = DOMAIN_OFF });
    }
    for (int i = 0; i < c->num_gates; i++) {
        other_add_rule(s, &(OtherRule) { c->base + c->gates[i], CLOCK_OFF,
                                         UINT32_MAX, .unless = CLOCK_ENABLE });
    }
    for (int i = 0; i < c->num_sources; i++) {
        other_add_rule(s, &(OtherRule) { c->base + c->sources[i],
                                         .and = UINT32_MAX & ~CLOCK_UPDATE });
    }
}

static void other_realize(DeviceState *dev, Error **errp)
{
    Sm7225OtherState *s = SM7225_OTHER(dev);
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;

    for (int i = 0; i < ARRAY_SIZE(other_rules); i++) {
        other_add_rule(s, &other_rules[i]);
    }
    for (int i = 0; i < ARRAY_SIZE(xpu_registers); i++) {
        other_add_rule(s, &(OtherRule) { xpu_registers[i] + XPU_IDR0,
                                         XPU_IDR0_REGISTERS |
            XPU_IDR0_COUNT(xpu_count(xpu_registers[i])) });
    }
    for (int i = 0; i < ARRAY_SIZE(xpu_memory); i++) {
        other_add_rule(s, &(OtherRule) { xpu_memory[i] + XPU_IDR0,
                                         XPU_IDR0_MEMORY |
            XPU_IDR0_COUNT(xpu_count(xpu_memory[i])) });
        other_add_rule(s, &(OtherRule) { xpu_memory[i] + XPU_IDR1,
                                         XPU_IDR1_MEMORY });
        for (int j = 0; j < DIV_ROUND_UP(xpu_count(xpu_memory[i]), 32); j++) {
            other_add_rule(s, &(OtherRule) { xpu_memory[i] + XPU_PRESENT +
                                             j * 4, UINT32_MAX });
        }
    }
    for (int i = 0; i < ARRAY_SIZE(vmidmt_bases); i++) {
        other_add_rule(s, &(OtherRule) { vmidmt_bases[i] + VMIDMT_IDR0,
                                         VMIDMT_IDR0_VALUE, UINT32_MAX });
        other_add_rule(s, &(OtherRule) { vmidmt_bases[i] + VMIDMT_IDR1,
                                         VMIDMT_IDR1_VALUE, UINT32_MAX });
    }
    for (int i = 0; i < SENSORS_UNITS; i++) {
        for (int j = 0; j < SENSORS_COUNT; j++) {
            other_add_rule(s, &(OtherRule) {
                SENSORS_BASE(i) + SENSORS_VALUE(j),
                SENSORS_VALID | SENSORS_TENTHS, UINT32_MAX });
        }
        other_add_rule(s, &(OtherRule) { SENSORS_BASE(i) + SENSORS_READY,
                                         SENSORS_READY_ALL, UINT32_MAX });
    }
    other_add_rule(s, &(OtherRule) { FUSES_SECURE_BOOT, FUSES_SECURE_BOOT_ON,
                                     UINT32_MAX });
    other_add_rule(s, &(OtherRule) { FUSES_MAKER_KEY, FUSES_MAKER_KEY_SET,
                                     UINT32_MAX });
    other_add_rule(s, &(OtherRule) { FUSES_SIGNED, FUSES_SIGNED_ON,
                                     UINT32_MAX });
    other_add_rule(s, &(OtherRule) { FUSES_PRODUCTION, FUSES_PRODUCTION_ON,
                                     UINT32_MAX });
    if (s->rpmb_has_key) {
        other_blow_fuse(s, FUSES_RPMB_KEY, FUSES_RPMB_KEY_SET);
    }
    other_add_rule(s, &(OtherRule) { FUSES_MODEL, FUSES_MODEL_VALUE,
                                     UINT32_MAX });
    for (int i = 0; i < ARRAY_SIZE(maker_hash); i += 4) {
        other_add_rule(s, &(OtherRule) { FUSES_MAKER + i,
                                         ldl_le_p(maker_hash + i),
                                         UINT32_MAX });
    }
    for (int i = 0; i < PDC_COUNT; i++) {
        other_add_rule(s, &(OtherRule) { PDC_BASE(i) + PDC_CHANNELS,
                                         PDC_CHANNELS_VALUE, UINT32_MAX });
        other_add_rule(s, &(OtherRule) { PDC_BASE(i) + PDC_STEPS,
                                         PDC_STEPS_VALUE, UINT32_MAX });
    }
    for (int i = 0; i < ARRAY_SIZE(clock_controllers); i++) {
        other_add_clocks(s, i);
    }
    for (int i = 0; i < ARRAY_SIZE(memory_updates); i++) {
        other_add_rule(s, &(OtherRule) { memory_updates[i], .and = ~1 });
    }
    for (int i = 0; i < ARRAY_SIZE(memory_controllers); i++) {
        uint32_t addr = memory_controllers[i] + MEMORY_UPDATE;

        other_add_rule(s, &(OtherRule) { addr, .and = ~1 });
        other_add_rule(s, &(OtherRule) { addr + 4, .and = ~1 });
    }
    for (int i = 0; i < MEMORY_NUM_PHYS; i++) {
        other_add_rule(s, &(OtherRule) { MEMORY_PHY(i) + MEMORY_PHY_PINS,
                                         16 << 8 | 16, UINT32_MAX });
        other_add_rule(s, &(OtherRule) { MEMORY_PHY(i) + MEMORY_PHY_LOCKED,
                                         BIT(12), UINT32_MAX });
        other_add_rule(s, &(OtherRule) { MEMORY_PHY(i) + MEMORY_PHY_READY,
                                         3, UINT32_MAX });
    }
    if (!s->rules_file) {
        return;
    }
    if (!g_file_get_contents(s->rules_file, &text, NULL, NULL)) {
        error_setg(errp, "cannot read %s", s->rules_file);
        return;
    }
    lines = g_strsplit(text, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        OtherRule rule = { .and = 0xffffffff };
        char word[16];

        if (sscanf(lines[i], "%x %x %x %x", &rule.addr, &rule.or,
                   &rule.and, &rule.when) >= 2) {
            other_add_rule(s, &rule);
        } else if (sscanf(lines[i], "%x %15s", &rule.addr, word) == 2 &&
                   !strcmp(word, "random")) {
            rule.random = true;
            other_add_rule(s, &rule);
        }
    }
}

static void other_reset_hold(Object *obj, ResetType type)
{
    Sm7225OtherState *s = SM7225_OTHER(obj);

    g_hash_table_remove_all(s->regs);
    for (int i = 0; i < ARRAY_SIZE(xpu_memory); i++) {
        for (int j = 0; j < xpu_count(xpu_memory[i]); j++) {
            uint32_t limits = xpu_memory[i] + XPU_PARTITIONS +
                              j * XPU_PARTITION_SIZE + XPU_LIMITS;

            for (int k = 0; k < XPU_LIMITS_SIZE; k += 8) {
                other_store(s, limits + k, (uint32_t)XPU_LIMIT_UNUSED);
                other_store(s, limits + k + 4, XPU_LIMIT_UNUSED >> 32);
            }
        }
    }
}

static void other_init(Object *obj)
{
    Sm7225OtherState *s = SM7225_OTHER(obj);

    s->regs = g_hash_table_new(NULL, NULL);
    s->fuses = g_hash_table_new(NULL, NULL);
    s->rules = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    s->seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    memory_region_init_io(&s->iomem, obj, &other_ops, s, TYPE_SM7225_OTHER,
                          SM7225_OTHER_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out_named(DEVICE(obj), &s->aop_start, "aop-start", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->modem_start, "modem-start", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->memory_done, "memory-done", 1);
    qdev_init_gpio_out_named(DEVICE(obj), s->core_on, "core-on",
                             SM7225_NUM_CORES);
}

static void other_finalize(Object *obj)
{
    Sm7225OtherState *s = SM7225_OTHER(obj);

    g_hash_table_destroy(s->regs);
    g_hash_table_destroy(s->fuses);
    g_hash_table_destroy(s->rules);
    g_hash_table_destroy(s->seen);
}

static const Property other_properties[] = {
    DEFINE_PROP_UINT64("ram-size", Sm7225OtherState, ram_size, 0),
    DEFINE_PROP_BOOL("rpmb-has-key", Sm7225OtherState, rpmb_has_key, false),
    DEFINE_PROP_STRING("rules", Sm7225OtherState, rules_file),
};

/* The storage controller of the machine cannot be saved either */
static const VMStateDescription other_vmstate = {
    .name = TYPE_SM7225_OTHER,
    .unmigratable = 1,
};

static void other_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Remaining registers of the SM7225";
    dc->realize = other_realize;
    dc->vmsd = &other_vmstate;
    device_class_set_props(dc, other_properties);
    RESETTABLE_CLASS(klass)->phases.hold = other_reset_hold;
}

static const TypeInfo other_types[] = {
    {
        .name = TYPE_SM7225_OTHER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm7225OtherState),
        .instance_init = other_init,
        .instance_finalize = other_finalize,
        .class_init = other_class_init,
    },
};

DEFINE_TYPES(other_types)
