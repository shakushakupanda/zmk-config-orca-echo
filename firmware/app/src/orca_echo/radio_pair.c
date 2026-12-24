/*
 * SPDX-License-Identifier: 0BSD
 *
 * Pairing with the 2.4 GHz receiver. The published library asks with 3 bytes: an opcode and the
 * interval. Its header ppt_sync_int.h also describes a longer request, sync_pair_req_t, that names
 * the protocol, the kind of device and its USB numbers, and the keyboard's own firmware sends that
 * one. This puts it in place of the short one, in a few forms that take turns.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "orca_echo.h"

#define OPCODE_PAIR_REQUEST 1
#define SHORT_REQUEST 3

#define FEATURE_MANY_DEVICES BIT(0) /* clear: one device for each receiver */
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

/* 0 0: the short request. The last one is what the keyboard's own firmware sends. */
static const struct {
    uint16_t protocol;
    uint16_t features;
} forms[] = {
    {0, 0},
    {3, 0x0203 & ~FEATURE_MANY_DEVICES},
    {1, 0},
    {3, 0x0203},
};

static uint8_t form;
static bool pairing;
static struct {
    uint8_t form; /* the request that was out when the packet came */
    uint8_t length;
    uint16_t count;
    uint8_t data[24];
} heard;

void orca_radio_pair_next(uint8_t attempt) { form = (attempt / 2) % ARRAY_SIZE(forms); }
void orca_radio_pairing(bool active) { pairing = active; }

void __real_ppt_push_tx_data(uint16_t length, uint8_t *data);
void __wrap_ppt_push_tx_data(uint16_t length, uint8_t *data) {
    if (length != SHORT_REQUEST || data[0] != OPCODE_PAIR_REQUEST || !forms[form].protocol) {
        __real_ppt_push_tx_data(length, data);
        return;
    }
    struct request request = {
        .opcode = OPCODE_PAIR_REQUEST,
        .interval_us = sys_get_le16(&data[1]),
        .protocol = forms[form].protocol,
        .features = forms[form].features,
        .device = DEVICE_KEYBOARD,
        .vendor = CONFIG_USB_DEVICE_VID,
        .product = CONFIG_USB_DEVICE_PID,
    };

    __real_ppt_push_tx_data(sizeof(request), (uint8_t *)&request);
}

bool __real_ppt_pop_rx_fifo(uint8_t entry, uint8_t *data, uint16_t length);
bool __wrap_ppt_pop_rx_fifo(uint8_t entry, uint8_t *data, uint16_t length) {
    const bool done = __real_ppt_pop_rx_fifo(entry, data, length);

    if (pairing && length) {
        heard.form = form;
        heard.length = MIN(length, UINT8_MAX);
        heard.count++;
        memcpy(heard.data, data, MIN(length, sizeof(heard.data)));
    }
    return done;
}

/* Bytes 1..: format, form in use, then form, length, how many and the start of the last packet. */
void orca_radio_pair_diag(uint8_t *data) {
    data[1] = 1;
    data[2] = form;
    data[3] = heard.form;
    data[4] = heard.length;
    sys_put_le16(heard.count, &data[5]);
    memcpy(&data[7], heard.data, sizeof(heard.data));
}
