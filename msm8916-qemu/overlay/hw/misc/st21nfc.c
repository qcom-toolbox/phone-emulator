/*
 * ST21NFC near field communication controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * There is no antenna: the chip starts, takes its settings, looks for cards
 * when it is told to, and never finds one. It has no secure elements either.
 *
 * Software talks to it with the messages of the NFC Controller Interface
 * (NCI): two bytes with type, group and number, the length, and the data. The
 * chip raises its interrupt when it has a message, which is then read in as
 * many pieces as software likes. The proprietary messages, and the versions
 * that Android compares with its own files, were found out from what the
 * phone's software does.
 */

#include "qemu/osdep.h"
#include "hw/misc/st21nfc.h"
#include "hw/core/irq.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(St21nfcState, ST21NFC)

#define HEADER_SIZE             3
#define MESSAGE_SIZE            (HEADER_SIZE + 255)
#define OUT_SIZE                2048    /* Several messages */
#define NOTHING                 0x7e    /* Read when there is no message */

/* The first byte: type and group. A command and its answer differ in these */
#define TYPE_MASK               0xe0
#define TYPE_DATA               0x00
#define TYPE_COMMAND            0x20
#define TYPE_RESPONSE           0x40
#define TYPE_NOTIFICATION       0x60
#define GROUP_MASK              0x0f

/*
 * Data on connection 1 is for the manager of the secure elements, by the rules
 * of ETSI TS 102 622: number of a pipe, instruction or answer, and data
 */
#define HCI_CONNECTION          0x001
#define HCI_MESSAGE             (HEADER_SIZE + 1)
#define HCI_DATA                (HEADER_SIZE + 2)
#define HCI_IS_COMMAND(x)       ((x) < 0x40)
#define HCI_SET_PARAMETER       0x01
#define HCI_GET_PARAMETER       0x02
#define HCI_CREATE_PIPE         0x10
#define HCI_OK                  0x80
#define HCI_SESSION             0x01    /* Parameter */
#define HCI_SESSION_SIZE        8
#define HCI_FIRST_PIPE          0x02

/* Group and number of the commands that have more to say than "done" */
#define CORE_RESET              0x000
#define CORE_INIT               0x001
#define CORE_SET_CONFIG         0x002
#define CORE_GET_CONFIG         0x003
#define CORE_CONN_CREATE        0x004
#define CORE_CONN_CREDITS       0x006
#define RF_FIELD_INFO           0x107
#define NFCEE_DISCOVER          0x200
#define PROP_SETTINGS           0xf02

#define STATUS_OK               0x00

/* CORE_SET_CONFIG: a setting for messages about the field of a reader */
#define CONFIG_FIELD_INFO       0x80

#define RESET_POWER_ON          0x01
#define RESET_COMMAND           0x02

/*
 * CORE_RESET_NTF: why, settings kept or not, NCI 2.0, made by ST. Then what ST
 * adds. Android loads its own program or settings into the chip if these are
 * others than in its files, so they are those of the Fairphone 4.
 */
#define NTF_REASON              0
#define NTF_FIRMWARE            7
#define NTF_LOADER              11
#define NTF_SETTINGS            28
#define NTF_SIZE                30
#define HARDWARE_VERSION        0x04
#define HARDWARE_REVISION       0x04
#define FIRMWARE_VERSION        0x01209280
#define SETTINGS_VERSION        0x737d

/*
 * PROP_SETTINGS reads or writes a block of settings:
 * what to do, 0, block, 1, 0, and to write, size and data.
 * What was read comes after a status, two bytes with 0, and its size.
 */
#define SETTINGS_READ           0x03
#define SETTINGS_WRITE          0x04
#define SETTINGS_BLOCKS         32
#define BLOCK_SIZE              240
#define UNWRITTEN_SIZE          146     /* Of one with only zeros */

struct St21nfcState {
    I2CSlave parent_obj;

    qemu_irq irq;
    bool in_reset;

    uint8_t in[MESSAGE_SIZE];
    uint32_t in_len;
    uint8_t out[OUT_SIZE];
    uint32_t out_len;

    uint8_t block[SETTINGS_BLOCKS * BLOCK_SIZE];
    uint8_t block_len[SETTINGS_BLOCKS];
    uint8_t session[HCI_SESSION_SIZE];
    uint8_t next_pipe;
};

static void st21nfc_update_irq(St21nfcState *s)
{
    qemu_set_irq(s->irq, s->out_len != 0);
}

static void st21nfc_message(St21nfcState *s, uint8_t type, uint32_t what,
                            const uint8_t *data, uint8_t len)
{
    if (s->out_len + HEADER_SIZE + len > OUT_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: software does not read\n",
                      TYPE_ST21NFC);
        return;
    }
    s->out[s->out_len++] = type | what >> 8;
    s->out[s->out_len++] = what;
    s->out[s->out_len++] = len;
    memcpy(s->out + s->out_len, data, len);
    s->out_len += len;
}

static void st21nfc_started(St21nfcState *s, uint8_t reason)
{
    uint8_t ntf[NTF_SIZE] = {
        [NTF_REASON] = reason, 0x01, 0x20, 0x02, NTF_SIZE - 5,
        HARDWARE_VERSION, HARDWARE_REVISION,
    };

    stl_be_p(ntf + NTF_FIRMWARE, FIRMWARE_VERSION);
    stw_be_p(ntf + NTF_SETTINGS, SETTINGS_VERSION);
    st21nfc_message(s, TYPE_NOTIFICATION, CORE_RESET, ntf, sizeof(ntf));
}

static void st21nfc_settings(St21nfcState *s, const uint8_t *data, uint8_t len)
{
    uint8_t reply[4 + BLOCK_SIZE] = { STATUS_OK };
    uint32_t block = len > 2 ? data[2] : SETTINGS_BLOCKS;

    if (block < SETTINGS_BLOCKS && data[0] == SETTINGS_WRITE && len > 6) {
        s->block_len[block] = MIN(len - 6, BLOCK_SIZE);
        memcpy(s->block + block * BLOCK_SIZE, data + 6, s->block_len[block]);
    } else if (block < SETTINGS_BLOCKS && data[0] == SETTINGS_READ) {
        uint8_t size = s->block_len[block] ?: UNWRITTEN_SIZE;

        reply[3] = size;
        memcpy(reply + 4, s->block + block * BLOCK_SIZE, size);
        st21nfc_message(s, TYPE_RESPONSE, PROP_SETTINGS, reply, size + 4);
        return;
    }
    st21nfc_message(s, TYPE_RESPONSE, PROP_SETTINGS, reply, 1);
}

/* How many settings, then number, size and data of each */
static bool st21nfc_wants_field_info(const uint8_t *data, uint8_t len)
{
    for (uint32_t i = 1; i + 2 < len; i += 2 + data[i + 1]) {
        if (data[i] == CONFIG_FIELD_INFO) {
            return data[i + 1] == 1 && data[i + 2] == 1;
        }
    }
    return false;
}

/* One message can be sent over connection 1, then this allows the next */
static void st21nfc_allow_data(St21nfcState *s)
{
    static const uint8_t credits[] = { 1, HCI_CONNECTION, 1 };

    st21nfc_message(s, TYPE_NOTIFICATION, CORE_CONN_CREDITS, credits,
                    sizeof(credits));
}

static void st21nfc_data(St21nfcState *s)
{
    uint8_t reply[2 + HCI_SESSION_SIZE] = { s->in[HEADER_SIZE], HCI_OK };
    uint8_t len = 2;

    st21nfc_allow_data(s);
    if (s->in_len < HCI_DATA || !HCI_IS_COMMAND(s->in[HCI_MESSAGE])) {
        return;
    }
    switch (s->in[HCI_MESSAGE]) {
    case HCI_SET_PARAMETER:
        if (s->in_len > HCI_DATA + HCI_SESSION_SIZE &&
            s->in[HCI_DATA] == HCI_SESSION) {
            memcpy(s->session, s->in + HCI_DATA + 1, HCI_SESSION_SIZE);
        }
        break;
    case HCI_GET_PARAMETER:             /* Of others there is nothing */
        if (s->in_len > HCI_DATA && s->in[HCI_DATA] == HCI_SESSION) {
            memcpy(reply + len, s->session, HCI_SESSION_SIZE);
            len += HCI_SESSION_SIZE;
        }
        break;
    case HCI_CREATE_PIPE:               /* From, to, and its number */
        if (s->in_len >= HCI_DATA + 3) {
            reply[len++] = 0x01;
            memcpy(reply + len, s->in + HCI_DATA, 3);
            len += 3;
            reply[len++] = s->next_pipe++;
        }
        break;
    default:
        break;
    }
    st21nfc_message(s, TYPE_DATA, HCI_CONNECTION << 8, reply, len);
}

static void st21nfc_command(St21nfcState *s)
{
    static const uint8_t init[] = {
        STATUS_OK,
        0x1a, 0x7e, 0x06, 0x00,         /* Features */
        0x02,                           /* Connections at a time */
        0x00, 0x02,                     /* Size of the routing table */
        0xff,                           /* Longest command */
        0xff, 0x01,                     /* Longest data, and how many */
        0x00, 0x01,                     /* Longest frame of NFC-V */
        0x03, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, /* Kinds of connections */
    };
    static const uint8_t connection[] = { STATUS_OK, 0xff, 0x01, 0x02 };
    static const uint8_t none[] = { STATUS_OK, 0x00 };
    uint32_t what = (s->in[0] & GROUP_MASK) << 8 | s->in[1];

    if ((s->in[0] & TYPE_MASK) != TYPE_COMMAND) {
        if (s->in[0] == (TYPE_DATA | HCI_CONNECTION)) {
            st21nfc_data(s);
        }
        return;
    }
    switch (what) {
    case CORE_RESET:
        st21nfc_message(s, TYPE_RESPONSE, what, none, 1);
        st21nfc_started(s, RESET_COMMAND);
        break;
    case CORE_INIT:
        st21nfc_message(s, TYPE_RESPONSE, what, init, sizeof(init));
        st21nfc_allow_data(s);
        break;
    case CORE_CONN_CREATE:
        st21nfc_message(s, TYPE_RESPONSE, what, connection,
                        sizeof(connection));
        break;
    case CORE_SET_CONFIG:               /* No setting was wrong */
        st21nfc_message(s, TYPE_RESPONSE, what, none, sizeof(none));
        if (st21nfc_wants_field_info(s->in + HEADER_SIZE, s->in[2])) {
            /* There is no field. Android's driver waits for this */
            st21nfc_message(s, TYPE_NOTIFICATION, RF_FIELD_INFO, none, 1);
        }
        break;
    case CORE_GET_CONFIG:               /* No settings follow */
    case NFCEE_DISCOVER:                /* No secure elements */
        st21nfc_message(s, TYPE_RESPONSE, what, none, sizeof(none));
        break;
    case PROP_SETTINGS:
        st21nfc_settings(s, s->in + HEADER_SIZE, s->in[2]);
        break;
    default:
        st21nfc_message(s, TYPE_RESPONSE, what, none, 1);
        break;
    }
}

static int st21nfc_event(I2CSlave *i2c, enum i2c_event event)
{
    St21nfcState *s = ST21NFC(i2c);

    switch (event) {
    case I2C_START_SEND:
        s->in_len = 0;
        return s->in_reset ? -1 : 0;
    case I2C_START_RECV:
        return s->in_reset ? -1 : 0;
    case I2C_FINISH:
        if (s->in_len >= HEADER_SIZE && s->in_len >= HEADER_SIZE + s->in[2]) {
            st21nfc_command(s);
        }
        s->in_len = 0;
        st21nfc_update_irq(s);
        return 0;
    default:
        return 0;
    }
}

static int st21nfc_send(I2CSlave *i2c, uint8_t data)
{
    St21nfcState *s = ST21NFC(i2c);

    if (s->in_len < MESSAGE_SIZE) {
        s->in[s->in_len++] = data;
    }
    return 0;
}

static uint8_t st21nfc_recv(I2CSlave *i2c)
{
    St21nfcState *s = ST21NFC(i2c);
    uint8_t data;

    if (!s->out_len) {
        return NOTHING;
    }
    data = s->out[0];
    memmove(s->out, s->out + 1, --s->out_len);
    return data;
}

static void st21nfc_restart(St21nfcState *s)
{
    s->in_len = s->out_len = 0;
}

static void st21nfc_set_reset(void *opaque, int n, int level)
{
    St21nfcState *s = opaque;
    bool started = s->in_reset && level;

    s->in_reset = !level;
    if (s->in_reset || started) {
        st21nfc_restart(s);
        if (started) {
            st21nfc_started(s, RESET_POWER_ON);
        }
        st21nfc_update_irq(s);
    }
}

static void st21nfc_reset_hold(Object *obj, ResetType type)
{
    St21nfcState *s = ST21NFC(obj);

    st21nfc_restart(s);
    memset(s->block, 0, sizeof(s->block));
    memset(s->block_len, 0, sizeof(s->block_len));
    memset(s->session, 0xff, sizeof(s->session));
    s->next_pipe = HCI_FIRST_PIPE;
}

static void st21nfc_reset_exit(Object *obj, ResetType type)
{
    st21nfc_update_irq(ST21NFC(obj));
}

static void st21nfc_init(Object *obj)
{
    qdev_init_gpio_out(DEVICE(obj), &ST21NFC(obj)->irq, 1);
    qdev_init_gpio_in(DEVICE(obj), st21nfc_set_reset, 1);
}

static bool st21nfc_lengths_ok(void *opaque, int version_id)
{
    St21nfcState *s = opaque;

    for (int i = 0; i < SETTINGS_BLOCKS; i++) {
        if (s->block_len[i] > BLOCK_SIZE) {
            return false;
        }
    }
    return s->in_len <= MESSAGE_SIZE && s->out_len <= OUT_SIZE;
}

static const VMStateDescription vmstate_st21nfc = {
    .name = TYPE_ST21NFC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, St21nfcState),
        VMSTATE_BOOL(in_reset, St21nfcState),
        VMSTATE_UINT8_ARRAY(in, St21nfcState, MESSAGE_SIZE),
        VMSTATE_UINT32(in_len, St21nfcState),
        VMSTATE_UINT8_ARRAY(out, St21nfcState, OUT_SIZE),
        VMSTATE_UINT32(out_len, St21nfcState),
        VMSTATE_UINT8_ARRAY(block, St21nfcState, SETTINGS_BLOCKS * BLOCK_SIZE),
        VMSTATE_UINT8_ARRAY(block_len, St21nfcState, SETTINGS_BLOCKS),
        VMSTATE_UINT8_ARRAY(session, St21nfcState, HCI_SESSION_SIZE),
        VMSTATE_UINT8(next_pipe, St21nfcState),
        VMSTATE_VALIDATE("lengths", st21nfc_lengths_ok),
        VMSTATE_END_OF_LIST()
    }
};

static void st21nfc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *ic = I2C_SLAVE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "ST21NFC near field communication controller";
    dc->vmsd = &vmstate_st21nfc;
    /* It has to be connected to the GPIOs in code */
    dc->user_creatable = false;
    ic->event = st21nfc_event;
    ic->send = st21nfc_send;
    ic->recv = st21nfc_recv;
    rc->phases.hold = st21nfc_reset_hold;
    rc->phases.exit = st21nfc_reset_exit;
}

static const TypeInfo st21nfc_types[] = {
    {
        .name = TYPE_ST21NFC,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(St21nfcState),
        .instance_init = st21nfc_init,
        .class_init = st21nfc_class_init,
    },
};

DEFINE_TYPES(st21nfc_types)
