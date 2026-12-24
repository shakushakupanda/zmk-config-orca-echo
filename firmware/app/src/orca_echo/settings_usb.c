/*
 * SPDX-License-Identifier: 0BSD
 *
 * USB interface of the settings page: 32-byte requests, each answered by a 32-byte reply that
 * starts with the same command, or with FF if the request was not understood.
 */
#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/usb_device.h> /* usb_hid.h needs this first */
#include <zephyr/usb/class/usb_hid.h>

#include <zmk/usb.h>

#include "orca_echo.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PACKET_SIZE 32
#define QUEUED_REQUESTS 8
#define SEND_TIMEOUT K_MSEC(50)
#define REJECTED 0xFF

#define SETUP_REPORT_TYPE(setup) ((setup)->wValue >> 8)
#define REPORT_TYPE_OUTPUT 2

/* Vendor page FF60, usage 61: the page finds the keyboard by these. */
static const uint8_t report_descriptor[] = {
    0x06, 0x60, 0xFF,              /* Usage Page (vendor, FF60) */
    0x09, 0x61,                    /* Usage (61) */
    0xA1, 0x01,                    /* Collection (Application) */
    0x15, 0x00, 0x26, 0xFF, 0x00,  /*   Logical range 0-255 */
    0x75, 0x08, 0x95, PACKET_SIZE, /*   32 fields of 8 bits */
    0x09, 0x62, 0x81, 0x02,        /*   Input: reply */
    0x09, 0x63, 0x91, 0x02,        /*   Output: request */
    0xC0,                          /* End Collection */
};

static const struct device *hid;
static K_SEM_DEFINE(reply_sent, 1, 1);
K_MSGQ_DEFINE(orca_requests, PACKET_SIZE, QUEUED_REQUESTS, 4);

static void send_reply(const uint8_t *packet) {
    const enum usb_dc_status_code status = zmk_usb_get_status();

    if (status == USB_DC_SUSPEND || zmk_usb_get_conn_state() != ZMK_USB_CONN_HID) {
        return;
    }
    /* If the last reply was never fetched, the time-out lets this one through. */
    k_sem_take(&reply_sent, SEND_TIMEOUT);

    const int err = hid_int_ep_write(hid, packet, PACKET_SIZE, NULL);
    if (err) {
        LOG_WRN("Reply not sent (%d)", err);
        k_sem_give(&reply_sent);
    }
}

static void answer_requests(struct k_work *work) {
    uint8_t packet[PACKET_SIZE];

    while (!k_msgq_get(&orca_requests, packet, K_NO_WAIT)) {
        if (!orca_keymap_command(packet, PACKET_SIZE) &&
            !orca_combo_command(packet, PACKET_SIZE) && !orca_macro_command(packet, PACKET_SIZE) &&
            !orca_os_keys_command(packet, PACKET_SIZE) &&
            !orca_motion_command(packet, PACKET_SIZE) &&
            !orca_device_command(packet, PACKET_SIZE)) {
            packet[0] = REJECTED;
        }
        send_reply(packet);
    }
}
static K_WORK_DEFINE(answer_work, answer_requests);

static void queue_request(const uint8_t *data, uint32_t length) {
    uint8_t packet[PACKET_SIZE] = {0};

    if (!length) {
        return;
    }
    memcpy(packet, data, MIN(length, PACKET_SIZE));
    if (k_msgq_put(&orca_requests, packet, K_NO_WAIT)) {
        LOG_WRN("Request dropped");
    }
    k_work_submit(&answer_work);
}

static void on_request(const struct device *dev) {
    uint8_t data[PACKET_SIZE];
    uint32_t length = 0;

    if (!hid_int_ep_read(dev, data, sizeof(data), &length)) {
        queue_request(data, length);
    }
}

static void on_reply_sent(const struct device *dev) { k_sem_give(&reply_sent); }

/* Some systems send reports over the control pipe instead. */
static int on_set_report(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    if (SETUP_REPORT_TYPE(setup) != REPORT_TYPE_OUTPUT) {
        return -ENOTSUP;
    }
    queue_request(*data, *len);
    return 0;
}

static const struct hid_ops callbacks = {
    .int_in_ready = on_reply_sent,
    .int_out_ready = on_request,
    .set_report = on_set_report,
};

static int settings_usb_init(void) {
    hid = device_get_binding("HID_1");
    if (!hid) {
        return -ENODEV;
    }
    usb_hid_register_device(hid, report_descriptor, sizeof(report_descriptor), &callbacks);
    return usb_hid_init(hid);
}
SYS_INIT(settings_usb_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
