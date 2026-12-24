/*
 * SPDX-License-Identifier: 0BSD
 *
 * Pairing with the 2.4 GHz receiver, first step: asking in the form the receiver knows.
 *
 * The published library speaks the older, one-to-one form. The receiver of the Orca echo wants the
 * newer one, called md1r in the library's headers. Those describe the request (sync_pair_req_t)
 * and most of the frame (the SYNC_..._MD1R_MODE values); the rest was read from the keyboard's
 * own 1.0.1 image:
 *
 *   4 bytes of address, 6 bits of length and 3 of header, most significant bit first, 2 Mbps,
 *   no CRC or whitening by the radio. The payload is a header byte, the data and a CRC-16
 *   (polynomial 1021, start FFFF), all but the CRC XORed with 9C before the CRC is taken.
 *
 * This only asks and records the answer.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "ppt_driver.h"
#include "ppt_sync.h"

#include "orca_echo.h"

#define OPCODE_PAIR_REQUEST 1
#define SHORT_REQUEST 3 /* what the library sends: the opcode and the interval */

#define DEVICE_KEYBOARD 1
#define WHITENING 0x9C
#define FRAME_EXTRA 3 /* header byte and CRC */
#define PDU_HEADER 2  /* the radio's own, in front of what it received */

#define ENTRIES 3 /* sets of settings in the radio */
#define TURNAROUND_US 80
#define ANSWER_WAIT 250
#define LONGEST_PAYLOAD 63

#define REG_PAYLOAD_LIMIT 0xEE
#define REG_ANSWER_WAIT 0x108
#define REG_FIFO 0xDC
#define REG_MODE 0x28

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

/* The first is what the keyboard's own firmware sends. */
static const struct {
    uint16_t protocol;
    uint16_t features;
} forms[] = {{3, 0x0303}, {3, 0x0303}, {3, 0x0203}, {1, 0x0003}};

static uint8_t form;
static bool pairing;
static struct {
    uint8_t form; /* the request that was out when the packet came */
    uint8_t length;
    bool intact;
    uint16_t count; /* with data */
    uint16_t empty; /* bare acknowledgements */
    uint8_t data[20];
} heard;

static void set_bits(uint16_t reg, uint16_t mask, uint16_t value) {
    ppt_write_reg(reg, (ppt_read_reg(reg) & ~mask) | value);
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

void orca_radio_pair_next(uint8_t attempt) { form = attempt % ARRAY_SIZE(forms); }
void orca_radio_pairing(bool active) { pairing = active; }

void __real_ppt_push_tx_data(uint16_t length, uint8_t *data);
void __wrap_ppt_push_tx_data(uint16_t length, uint8_t *data) {
    if (!pairing || length != SHORT_REQUEST || data[0] != OPCODE_PAIR_REQUEST) {
        __real_ppt_push_tx_data(length, data);
        return;
    }
    const struct request request = {
        .opcode = OPCODE_PAIR_REQUEST,
        .interval_us = sys_get_le16(&data[1]),
        .protocol = forms[form].protocol,
        .features = forms[form].features,
        .device = DEVICE_KEYBOARD,
        .vendor = CONFIG_USB_DEVICE_VID,
        .product = CONFIG_USB_DEVICE_PID,
    };
    uint8_t frame[sizeof(request) + FRAME_EXTRA] = {0};

    memcpy(&frame[1], &request, sizeof(request));
    sys_put_le16(whiten(frame, 1 + sizeof(request)), &frame[1 + sizeof(request)]);
    use_md1r_frames();
    __real_ppt_push_tx_data(sizeof(frame), frame);
}

bool __real_ppt_pop_rx_fifo(uint8_t entry, uint8_t *data, uint16_t length);
bool __wrap_ppt_pop_rx_fifo(uint8_t entry, uint8_t *data, uint16_t length) {
    const bool done = __real_ppt_pop_rx_fifo(entry, data, length);

    if (!pairing) {
        return done;
    }
    if (length <= PDU_HEADER) {
        heard.empty++;
        return done;
    }
    uint8_t copy[64];
    const size_t size = MIN(length - PDU_HEADER, sizeof(copy));

    memcpy(copy, &data[PDU_HEADER], size);
    heard.intact = size > 2 && crc16_itu_t(0xFFFF, copy, size - 2) == sys_get_le16(&copy[size - 2]);
    if (heard.intact) {
        whiten(copy, size - 2);
    }
    heard.form = form;
    heard.length = size;
    heard.count++;
    memset(heard.data, 0, sizeof(heard.data));
    memcpy(heard.data, copy, MIN(size, sizeof(heard.data)));
    return done;
}

/* Bytes 1..: format, form in use, then of the last packet the form, length and whether its CRC was
 * right, how many came with data and without, and the start of the last one, without whitening if
 * it was right. */
void orca_radio_pair_diag(uint8_t *data) {
    data[1] = 2;
    data[2] = form;
    data[3] = heard.form;
    data[4] = heard.length;
    data[5] = heard.intact;
    sys_put_le16(heard.count, &data[6]);
    sys_put_le16(heard.empty, &data[8]);
    memcpy(&data[10], heard.data, sizeof(heard.data));
}
