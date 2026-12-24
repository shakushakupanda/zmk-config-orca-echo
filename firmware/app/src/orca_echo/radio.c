/*
 * SPDX-License-Identifier: 0BSD
 *
 * The 2.4 GHz link to the receiver that comes with the keyboard.
 *
 * The published library does the work: timing, hopping, repeating, heartbeats. It speaks an older
 * form of the protocol, though. The receiver wants the one called md1r in the library's headers,
 * which differs in the packets only, so this file sits between the library and the radio and
 * translates them. What the headers leave open was read from the keyboard's own 1.0.1 image:
 *
 *   4 bytes of address, 6 bits of length and 3 of header, most significant bit first, 2 Mbps, no
 *   CRC or whitening by the radio. The payload is a header byte, the data as the library makes it
 *   and a CRC-16 (polynomial 1021, start FFFF), all but the CRC XORed with 9C before it is taken.
 *   Sequence numbers are in the header byte, and a packet with a good CRC is the acknowledgement.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include <os_mem.h>

#include "ppt_driver.h"
#include "ppt_sync.h"
#include "ppt_sync_master.h"

#include "orca_echo.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* First byte of a packet. */
#define OPCODE_EMPTY 0
#define OPCODE_PAIR_REQUEST 1
#define OPCODE_PAIR_ANSWER 2
#define OPCODE_CONNECT_REQUEST 4
#define OPCODE_CONNECT_ANSWER 5
#define OPCODE_HEARTBEAT 6
#define OPCODE_COMPUTER_STATE 7
#define OPCODE_STATE_FOR_APP 0x40 /* what src/ppt/keyboard_ppt_app.c knows for the same */

/* Header byte */
#define SEQUENCE 0x03
#define FIRST_PART 0x04
#define MORE_PARTS 0x08

#define WHITENING 0x9C
#define CRC_BYTES 2
#define PDU_HEADER 2 /* the radio's own, in front of what it received */
#define LONGEST_PAYLOAD 63

#define ENTRIES 3 /* sets of settings in the radio */
#define TURNAROUND_US 80
#define ANSWER_WAIT 250
#define LOST_AFTER_US 8000
#define SEARCH_US 1500000
#define PAIR_RSSI_MIN -90

#define REG_SEQUENCE_OUT 0x80 /* what the library writes the sequence number to */
#define REG_SENT 0x64
#define REG_RX_LENGTH 0x52
#define REG_RX_RESULT 0x54
#define REG_RX_HEADER 0x56
#define REG_PAYLOAD_LIMIT 0xEE
#define REG_ANSWER_WAIT 0x108
#define REG_FIFO 0xDC
#define REG_MODE 0x28

#define RESULT_BAD_CRC BIT(1)
#define RESULT_RECEIVED BIT(3)

#define DEVICE_KEYBOARD 1
struct request {
    uint8_t opcode;
    uint16_t interval_us;
    uint16_t protocol;
    uint16_t features;
    uint8_t device;
    uint16_t vendor;
    uint16_t product;
    uint32_t serial;
} __packed;

#define CHANNELS 12
#define CHANNEL_BASE_MHZ 2400
#define ANSWER_HAS_CHANNELS BIT(8)
struct answer {
    uint8_t opcode;
    uint32_t address;
    uint16_t protocol;
    uint16_t features;
    uint8_t type;
    uint8_t device;
    uint8_t channels[CHANNELS]; /* left out by some receivers */
} __packed;
#define SHORT_ANSWER offsetof(struct answer, channels)

/* The library's state, its first bytes. */
extern uint8_t sync_master_ctx[];
#define STATE sync_master_ctx[0]
#define STATE_IDLE 0
#define STATE_CONNECTING 1
#define ROLE sync_master_ctx[1]
#define ROLE_PAIRING 1
#define ROLE_PAIRED 2
#define PAIR_STEP sync_master_ctx[2]
#define PAIR_STEP_CONFIRM 1
#define SEQUENCE_OUT sync_master_ctx[0x0D]
#define SEQUENCE_IN sync_master_ctx[0x0E]

/* The start of the library's sync_ctx (ppt_sync_int.h). */
struct channel {
    uint16_t mhz;
    uint8_t bank;
    uint8_t channel;
    int16_t rssi;
};
extern struct {
    uint8_t reserved[0x0C];
    uint8_t channel_count;
    uint8_t group_count;
    uint8_t current;
    struct channel *channels;
} sync_ctx;

static const uint8_t default_channels[CHANNELS] = {32, 47, 62, 77, 7, 22, 37, 52, 42, 57, 72, 13};

/* The receiver has answered the first so far. The second is what the keyboard's own firmware sends. */
static const struct {
    uint16_t protocol;
    uint16_t features;
} forms[] = {{1, 0x0003}, {3, 0x0303}, {3, 0x0203}};
static uint8_t form;

/* Kept in flash along with the library's own record of the address. */
struct pairing {
    uint32_t address;
    uint8_t device;
    uint8_t channels[CHANNELS];
} __packed;
static struct pairing paired; /* the receiver in use */
static struct pairing offered; /* from the last answer */

static struct {
    uint32_t good;
    uint32_t bad;
    uint8_t header;
    uint8_t answer_form;
    uint8_t answer_length;
    uint8_t answer[16];
} seen;

/* ---- Settings of the radio ---- */

static uint16_t (*read_radio)(uint16_t reg);
static void (*write_radio)(uint16_t reg, uint16_t value);

static void set_bits(uint16_t reg, uint16_t mask, uint16_t value) {
    write_radio(reg, (read_radio(reg) & ~mask) | value);
}

static void use_md1r_frames(void) {
    ppt_phy_entry_param_t entry = {.preamble_len = 1, .tx_phy = PPT_PHY_TYPE_BLE_2M};
    ppt_white_entry_param_t no_white = {.len = 0, .value = {.poly = 0x91, .init = 0x53}};
    ppt_white_param_t white_off = {.enable = false};
    ppt_pkt_format_t format = {
        .addr_len = 4,
        .hp_len = 0,
        .length_len = 6,
        .hs_len = 3,
        .header_order = PPT_FIELD_BIT_ORDER_MSB,
        .payload_order = PPT_FIELD_BIT_ORDER_MSB,
    };
    ppt_crc_param_t no_crc = {0};

    /* The library sets the receiving side and the channel, the same for both forms. */
    for (int i = 0; i < ENTRIES; i++) {
        ppt_set_phy_entry_param(i, &entry);
        ppt_set_white_entry_param(i, &no_white);
    }
    ppt_set_white_param(&white_off);
    ppt_set_pkt_format(&format);
    ppt_set_crc_param(&no_crc);
    set_bits(REG_FIFO, 0, 0x200);
    set_bits(REG_MODE, 0, 0x800);
    set_bits(REG_PAYLOAD_LIMIT, 0x3FF, LONGEST_PAYLOAD);
    set_bits(REG_ANSWER_WAIT, 0xF0FF, 0x1000 | ANSWER_WAIT);
    ppt_set_tifs(TURNAROUND_US);
}

/* XOR and CRC in place; returns the CRC of the whitened bytes. */
static uint16_t whiten(uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        data[i] ^= WHITENING;
    }
    return crc16_itu_t(0xFFFF, data, length);
}

static void use_channels(const uint8_t *offsets) {
    if (!sync_ctx.channels || sync_ctx.channel_count != CHANNELS) {
        return;
    }
    const unsigned int key = irq_lock();

    for (int i = 0; i < CHANNELS; i++) {
        struct channel *channel = &sync_ctx.channels[i];

        channel->mhz = CHANNEL_BASE_MHZ + offsets[i];
        ppt_get_bank_channel(channel->mhz, &channel->bank, &channel->channel);
    }
    irq_unlock(key);
}

static bool valid_channels(const uint8_t *offsets) {
    for (int i = 0; i < CHANNELS; i++) {
        if (offsets[i] < 1 || offsets[i] > 78) {
            return false;
        }
    }
    return true;
}

/* The radio reads and writes these by itself, and cannot reach the processor's own memory, where
 * ordinary variables are. */
#define FRAME_SIZE ROUND_UP(PDU_HEADER + LONGEST_PAYLOAD, 4)
#define FRAMES_OUT 4 /* the radio may still be reading the one before */
static uint8_t *received;
static uint8_t *frames_out;

/* ---- Receiving: called from the library's interrupt handler ---- */

static uint8_t whole[96]; /* a long packet arrives in parts */
static uint8_t whole_length;
static struct {
    bool ready;
    bool good;
    uint8_t sequence;
    uint8_t length;
    uint8_t data[sizeof(whole)];
} translated;

bool __real_ppt_pop_rx_fifo(uint8_t entry, uint8_t *data, uint16_t length);

static void deliver(const uint8_t *data, uint8_t length) {
    memcpy(translated.data, data, length);
    translated.length = length;
}

static void deliver_opcode(uint8_t opcode) { deliver(&opcode, 1); }

static void take_answer(const uint8_t *data, uint8_t length) {
    struct answer answer = {0};

    memcpy(&answer, data, MIN(length, sizeof(answer)));
    offered.address = answer.address;
    offered.device = answer.device;
    memcpy(offered.channels,
           length == sizeof(answer) && (answer.features & ANSWER_HAS_CHANNELS) &&
                   valid_channels(answer.channels)
               ? answer.channels
               : default_channels,
           CHANNELS);
    deliver(data, 1 + sizeof(answer.address)); /* the older form ends there */
}

/* The receiver tells about the computer in every reply. */
#define STATE_UNKNOWN 0xFF
static uint8_t computer_state = STATE_UNKNOWN;

static void take_computer_state(const uint8_t *data, uint8_t length) {
    if (length < 3 || data[2] == computer_state) {
        deliver_opcode(OPCODE_EMPTY);
        return;
    }
    computer_state = data[2];
    const uint8_t usb = (computer_state >> 5) & 3;
    const uint8_t report[] = {OPCODE_STATE_FOR_APP, usb == 3 ? 1 : usb, computer_state & 7};
    deliver(report, sizeof(report));
}

static void take_part(uint8_t header, const uint8_t *data, uint8_t length) {
    if ((header & SEQUENCE) == SEQUENCE_IN) { /* repeated */
        deliver_opcode(OPCODE_EMPTY);
        return;
    }
    if (header & FIRST_PART) {
        whole_length = 0;
    }
    if (whole_length + length > sizeof(whole)) {
        whole_length = 0;
        deliver_opcode(OPCODE_EMPTY);
        return;
    }
    memcpy(&whole[whole_length], data, length);
    whole_length += length;
    if ((header & MORE_PARTS) || !whole_length) {
        deliver_opcode(OPCODE_EMPTY);
    } else {
        deliver(whole, whole_length);
    }
}

/* Takes the packet out of the radio and checks it, as the radio itself does with the older form. */
static uint16_t receive(uint16_t result) {
    const uint16_t length = read_radio(REG_RX_LENGTH);
    uint8_t *frame = &received[PDU_HEADER];

    translated.ready = true;
    translated.good = false;
    translated.length = 0;
    translated.sequence = 0;
    if (length > LONGEST_PAYLOAD) {
        return result | RESULT_BAD_CRC;
    }
    __real_ppt_pop_rx_fifo(0, received, length + PDU_HEADER);
    if (!(result & RESULT_RECEIVED) || length < 2 + CRC_BYTES) {
        return result | RESULT_BAD_CRC;
    }
    const uint8_t size = length - CRC_BYTES;

    if (crc16_itu_t(0xFFFF, frame, size) != sys_get_le16(&frame[size])) {
        seen.bad++;
        return result | RESULT_BAD_CRC;
    }
    whiten(frame, size);
    /* The top bits say something about the receiver's devices. They do not match the number in its
     * answer, and are of no use here, as the address is this keyboard's own. */
    seen.header = frame[0];
    seen.good++;
    translated.good = true;
    translated.sequence = frame[0] & SEQUENCE;

    const uint8_t *data = &frame[1];
    const uint8_t count = size - 1;

    if (ROLE == ROLE_PAIRING && data[0] == OPCODE_PAIR_ANSWER) {
        seen.answer_form = form;
        seen.answer_length = size;
        memset(seen.answer, 0, sizeof(seen.answer));
        memcpy(seen.answer, frame, MIN(size, sizeof(seen.answer)));
    }
    if (ROLE == ROLE_PAIRING && PAIR_STEP != PAIR_STEP_CONFIRM && data[0] == OPCODE_PAIR_ANSWER &&
        (count == SHORT_ANSWER || count == sizeof(struct answer))) {
        take_answer(data, count);
    } else if (ROLE == ROLE_PAIRED && STATE == STATE_CONNECTING) {
        deliver_opcode(OPCODE_CONNECT_ANSWER); /* any reply will do */
    } else if (frame[0] & (FIRST_PART | MORE_PARTS)) {
        take_part(frame[0], data, count);
    } else if (data[0] == OPCODE_COMPUTER_STATE) {
        take_computer_state(data, count);
    } else {
        deliver(data, count);
    }
    return result & ~RESULT_BAD_CRC;
}

bool __wrap_ppt_pop_rx_fifo(uint8_t entry, uint8_t *data, uint16_t length) {
    if (!translated.ready) {
        return __real_ppt_pop_rx_fifo(entry, data, length);
    }
    memcpy(data, received, PDU_HEADER);
    memcpy(&data[PDU_HEADER], translated.data,
           MIN((size_t)(length - PDU_HEADER), sizeof(translated.data)));
    return true;
}

static uint16_t read_translated(uint16_t reg) {
    uint16_t value;

    if (STATE == STATE_IDLE || !k_is_in_isr()) {
        return read_radio(reg);
    }
    switch (reg) {
    case REG_RX_RESULT:
        return receive(read_radio(reg));
    case REG_RX_HEADER:
        /* Acknowledged and sequence number, where the older form has them. */
        return translated.good | translated.sequence << 1;
    case REG_RX_LENGTH:
        return translated.length;
    case REG_SENT:
        /* The library compares 7 bits of the sequence number; the radio keeps 2. */
        value = read_radio(reg);
        if (((value >> 9) & SEQUENCE) == (SEQUENCE_OUT & SEQUENCE)) {
            value = (value & BIT_MASK(9)) | (uint16_t)((SEQUENCE_OUT & 0x7F) << 9);
        }
        return value;
    default:
        return read_radio(reg);
    }
}

static void write_translated(uint16_t reg, uint16_t value) {
    write_radio(reg, reg == REG_SEQUENCE_OUT && STATE != STATE_IDLE ? value & 7 : value);
}

static void stand_between(void) {
    if (ppt_read_reg != read_translated) {
        read_radio = ppt_read_reg;
        ppt_read_reg = read_translated;
    }
    if (ppt_write_reg != write_translated) {
        write_radio = ppt_write_reg;
        ppt_write_reg = write_translated;
    }
}

/* ---- Sending ---- */

bool __real_ppt_push_tx_fifo(uint8_t entry, uint8_t *data, uint16_t length);
bool __wrap_ppt_push_tx_fifo(uint8_t entry, uint8_t *data, uint16_t length) {
    static uint8_t next;

    if (STATE == STATE_IDLE || !frames_out || !length || length > LONGEST_PAYLOAD - 1 - CRC_BYTES) {
        return __real_ppt_push_tx_fifo(entry, data, length);
    }
    stand_between();
    uint8_t *frame = &frames_out[next++ % FRAMES_OUT * FRAME_SIZE];
    uint8_t *body = &frame[1];

    frame[0] = SEQUENCE_OUT & SEQUENCE;
    if (data[0] == OPCODE_PAIR_REQUEST) {
        const struct request request = {
            .opcode = OPCODE_PAIR_REQUEST,
            .interval_us = sys_get_le16(&data[1]),
            .protocol = forms[form].protocol,
            .features = forms[form].features,
            .device = DEVICE_KEYBOARD,
            .vendor = CONFIG_USB_DEVICE_VID,
            .product = CONFIG_USB_DEVICE_PID,
        };
        length = sizeof(request);
        memcpy(body, &request, length);
    } else {
        memcpy(body, data, length);
        if (data[0] == OPCODE_HEARTBEAT && length == 3) {
            sys_put_le16(sys_get_le16(&data[1]) * 2, &body[1]); /* half milliseconds here */
        }
    }
    if (data[0] == OPCODE_PAIR_REQUEST || data[0] == OPCODE_CONNECT_REQUEST) {
        /* The library has just set the radio up in its own way. */
        translated.ready = false;
        use_md1r_frames();
    }
    sys_put_le16(whiten(frame, 1 + length), &frame[1 + length]);
    return __real_ppt_push_tx_fifo(entry, frame, 1 + length + CRC_BYTES);
}

/* ---- Pairing and connecting ---- */

static void save_pairing(struct k_work *work) {
    const int err = settings_save_one("orcaradio/pairing", &paired, sizeof(paired));

    if (err) {
        LOG_ERR("Receiver not saved (%d)", err);
    }
}
static K_WORK_DEFINE(save_work, save_pairing);

static int load(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    struct pairing record;

    if (len == sizeof(record) && read_cb(cb_arg, &record, sizeof(record)) == sizeof(record) &&
        valid_channels(record.channels)) {
        paired = record;
    }
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcaradio, "orcaradio", NULL, load, NULL, NULL);

void orca_radio_load(void) { settings_load_subtree("orcaradio"); }

/* The receiver stays at the common address until it has the confirmation; the library would
 * change over before sending it. */
void __real_sync_acc_set(sync_acc_t address);
void __wrap_sync_acc_set(sync_acc_t address) {
    if (ROLE != ROLE_PAIRING || PAIR_STEP != PAIR_STEP_CONFIRM) {
        __real_sync_acc_set(address);
    }
}

/* The library calls this once the receiver has confirmed. */
sync_err_code_t __real_sync_nvm_set_bond_info(sync_bond_info_t *bond);
sync_err_code_t __wrap_sync_nvm_set_bond_info(sync_bond_info_t *bond) {
    paired = offered;
    computer_state = STATE_UNKNOWN;
    use_channels(paired.channels);
    __real_sync_acc_set(bond->acc);
    k_work_submit(&save_work);
    return __real_sync_nvm_set_bond_info(bond);
}

/* Between heartbeats the library lets the radio sleep, and waking up undoes stand_between(). */
static bool may_sleep(uint32_t *wakeup_time) { return STATE == STATE_IDLE; }

void orca_radio_init(void) {
    ppt_dlps_reg_mac_check_cb(may_sleep);
    if (!frames_out) {
        uint8_t *memory = os_mem_zalloc(RAM_TYPE_BUFFER_ON, (1 + FRAMES_OUT) * FRAME_SIZE);

        if (memory) {
            received = memory;
            frames_out = memory + FRAME_SIZE;
        }
    }
    sync_tifs_set(0, TURNAROUND_US);
    sync_tifs_set(1, TURNAROUND_US);
    sync_time_set(SYNC_TIME_PARAM_SYNC_LOST_PERIOD, LOST_AFTER_US);
    sync_time_set(SYNC_TIME_PARAM_SYNC_FAST_PERIOD, SEARCH_US);
    sync_pair_rssi_set(PAIR_RSSI_MIN);
}

void exit_lowpower(void); /* src/main.c */

void orca_radio_before_pairing(uint8_t attempt) {
    form = attempt % ARRAY_SIZE(forms);
    exit_lowpower();
    use_channels(default_channels);
}

void orca_radio_before_connecting(void) {
    if (!paired.address) {
        orca_radio_load();
    }
    computer_state = STATE_UNKNOWN;
    exit_lowpower();
    use_channels(valid_channels(paired.channels) ? paired.channels : default_channels);
}

/* Bytes 1..: format, form of the request, the library's state, role and step, channel, then how
 * many packets were good and broken, the last header, which form was answered and the answer. */
void orca_radio_diag(uint8_t *data) {
    data[1] = 4;
    data[2] = form;
    data[3] = STATE;
    data[4] = ROLE;
    data[5] = PAIR_STEP;
    data[6] = sync_ctx.current;
    sys_put_le24(seen.good, &data[7]);
    sys_put_le16(MIN(seen.bad, UINT16_MAX), &data[10]);
    data[12] = seen.header;
    data[13] = seen.answer_form;
    data[14] = seen.answer_length;
    memcpy(&data[15], seen.answer, sizeof(seen.answer));
}
