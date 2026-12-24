/*
 * SPDX-License-Identifier: 0BSD
 *
 * Tells which system the keyboard is connected to and starts on the layer chosen for it.
 *
 * Over Bluetooth, src/gatt_disc.c reads the maker's name from the computer or phone a few
 * seconds after it connects, so the answer for each slot is remembered in flash.
 *
 * Over USB, systems differ in how they ask for descriptors while they set up a USB device:
 *   Windows  asks for 255 bytes of the configuration descriptor at once
 *   macOS    asks for the first 2 bytes of a string, then for all of it (iOS does the same)
 *   Linux    asks for 9 bytes of the configuration, and for strings with room for 255
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usb_device.h>

#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/ppt/keyboard_ppt_app.h>
#include <zmk/usb.h>

#include "orca_echo.h"

#define SETUP_SIZE 8
#define FULL_READ 255
#define HEADER_READ 2

/* Strings may still be read for a moment after the keyboard is configured. */
#define DECIDE_DELAY_MS 800

#define LOG_ENTRIES 9
#define LOG_ENTRY_SIZE 3

/* Set by src/usb.c, cleared by a bus reset. */
extern uint8_t usb_configured;

/* Written from the USB interrupt. */
static struct {
    bool whole_configuration;
    bool string_header;
    bool long_string;
    bool finished; /* the host has configured the keyboard */
    uint32_t connection;
    uint8_t count;
    uint8_t log[LOG_ENTRIES * LOG_ENTRY_SIZE]; /* type, index, length */
} asked;

static enum orca_host_os host_os;
static uint8_t applied_layer = ORCA_KEEP_LAYER;
static uint32_t handled_connection;

static void look_at_request(const uint8_t *setup) {
    const uint8_t request = setup[1], index = setup[2], type = setup[3];
    const uint16_t length = sys_get_le16(&setup[6]);

    if (asked.finished && !usb_configured) {
        /* First request after a reset: another host, or the same one starting over. */
        const uint32_t connection = asked.connection + 1;

        memset(&asked, 0, sizeof(asked));
        asked.connection = connection;
    }
    if (setup[0] == 0x00 && request == USB_SREQ_SET_CONFIGURATION) {
        asked.finished = true;
        return;
    }
    if (setup[0] != 0x80 || request != USB_SREQ_GET_DESCRIPTOR) {
        return;
    }
    if (type == USB_DESC_CONFIGURATION && length == FULL_READ) {
        asked.whole_configuration = true;
    } else if (type == USB_DESC_STRING && !asked.finished) {
        /* Later string requests may come from any program. */
        asked.string_header |= length == HEADER_READ;
        asked.long_string |= length >= FULL_READ;
    }
    if (asked.count < LOG_ENTRIES) {
        uint8_t *entry = &asked.log[asked.count++ * LOG_ENTRY_SIZE];

        entry[0] = type;
        entry[1] = index;
        entry[2] = MIN(length, UINT8_MAX);
    }
}

/* The linker sends the USB stack's calls of usb_dc_ep_read here (see CMakeLists.txt). */
int __real_usb_dc_ep_read(const uint8_t ep, uint8_t *const data, const uint32_t max_data_len,
                          uint32_t *const read_bytes);

int __wrap_usb_dc_ep_read(const uint8_t ep, uint8_t *const data, const uint32_t max_data_len,
                          uint32_t *const read_bytes) {
    const int err = __real_usb_dc_ep_read(ep, data, max_data_len, read_bytes);

    /* Only the setup stage is read without asking for the length. */
    if (!err && ep == USB_CONTROL_EP_OUT && data && max_data_len == SETUP_SIZE && !read_bytes) {
        look_at_request(data);
    }
    return err;
}

static enum orca_host_os guess(void) {
    if (asked.whole_configuration) {
        return ORCA_HOST_WINDOWS;
    }
    if (asked.string_header) {
        return ORCA_HOST_MAC;
    }
    return asked.long_string ? ORCA_HOST_LINUX : ORCA_HOST_UNKNOWN;
}

static bool on_usb(void) { return zmk_endpoints_selected().transport == ZMK_TRANSPORT_USB; }

static uint8_t chosen_layer(void) {
    uint8_t layer = ORCA_LAYER_BY_HOST;

    switch (zmk_endpoints_selected().transport) {
    case ZMK_TRANSPORT_BLE:
        layer = orca_config.bluetooth_layer[zmk_ble_active_profile_index()];
        break;
    case ZMK_TRANSPORT_PPT:
        return orca_config.radio_layer;
    default:
        break;
    }
    return layer == ORCA_LAYER_BY_HOST ? orca_config.os_layer[host_os] : layer;
}

static void apply_layer(void) {
    const uint8_t layer = chosen_layer();

    applied_layer = layer;
    if (layer < ZMK_KEYMAP_LAYERS_LEN) {
        zmk_keymap_layer_to(layer);
    }
}

static void decide(struct k_work *work) {
    if (!on_usb() || !asked.finished || handled_connection == asked.connection + 1) {
        return;
    }
    if (!orca_config_ready()) {
        k_work_schedule(k_work_delayable_from_work(work), K_MSEC(DECIDE_DELAY_MS));
        return;
    }
    handled_connection = asked.connection + 1;
    host_os = guess();
    apply_layer();
}
static K_WORK_DELAYABLE_DEFINE(decide_work, decide);

/* ---- Bluetooth and the 2.4 GHz receiver ---- */

#define WATCH_MS 250

/* In src/gatt_disc.c: 0 not known yet, else as enum orca_host_os. */
uint8_t zmk_ble_host_os(void);
void zmk_ble_host_os_forget(void);

static bool wireless_connected;
static uint8_t slot_os[ORCA_BLUETOOTH_SLOTS];

static int load_slots(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    uint8_t stored[ORCA_BLUETOOTH_SLOTS];

    if (len == sizeof(stored) && read_cb(cb_arg, stored, sizeof(stored)) == sizeof(stored)) {
        for (int i = 0; i < ORCA_BLUETOOTH_SLOTS; i++) {
            slot_os[i] = stored[i] < ORCA_HOST_COUNT ? stored[i] : ORCA_HOST_UNKNOWN;
        }
    }
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcahosts, "orcahosts", NULL, load_slots, NULL, NULL);

void orca_host_os_load(void) { settings_load_subtree("orcahosts"); }

static void watch_wireless(struct k_work *work) {
    static uint8_t slot;
    const enum zmk_transport transport = zmk_endpoints_selected().transport;

    k_work_schedule(k_work_delayable_from_work(work), K_MSEC(WATCH_MS));
    if (transport == ZMK_TRANSPORT_USB || !orca_config_ready()) {
        wireless_connected = false;
        return;
    }
    const bool bluetooth = transport == ZMK_TRANSPORT_BLE;
    const bool connected =
        bluetooth ? zmk_ble_active_profile_is_connected() : zmk_ppt_is_ready();
    const uint8_t now_slot = bluetooth ? zmk_ble_active_profile_index() : 0;

    if (connected && (!wireless_connected || slot != now_slot)) {
        slot = now_slot;
        wireless_connected = true;
        zmk_ble_host_os_forget(); /* it may still be that of another slot */
        host_os = bluetooth ? slot_os[slot] : ORCA_HOST_UNKNOWN;
        apply_layer();
    }
    wireless_connected = connected;
    if (!connected || !bluetooth) {
        return;
    }
    const uint8_t found = zmk_ble_host_os();

    if (found && found < ORCA_HOST_COUNT && found != slot_os[slot]) {
        slot_os[slot] = host_os = found;
        settings_save_one("orcahosts/os", slot_os, sizeof(slot_os));
        orca_host_os_config_changed();
    }
}
static K_WORK_DELAYABLE_DEFINE(watch_work, watch_wireless);

static int watch_init(void) {
    k_work_schedule(&watch_work, K_MSEC(WATCH_MS));
    return 0;
}
SYS_INIT(watch_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* The layer decides if one of its own is set for a Mac, as it may have been chosen by hand, and as
 * nothing else is known behind the 2.4 GHz receiver. */
bool orca_host_is_apple(void) {
    const uint8_t layer = orca_config.os_layer[ORCA_HOST_MAC];

    return host_os == ORCA_HOST_MAC ||
           (layer != ORCA_KEEP_LAYER && layer != orca_config.os_layer[ORCA_HOST_WINDOWS] && layer &&
            zmk_keymap_layer_active(layer));
}

/* A layer chosen by hand stays until the next connection, so only a new setting counts. */
void orca_host_os_config_changed(void) {
    if ((on_usb() ? handled_connection != 0 : wireless_connected) &&
        chosen_layer() != applied_layer) {
        apply_layer();
    }
}

static int usb_listener(const zmk_event_t *eh) {
    if (zmk_usb_get_conn_state() == ZMK_USB_CONN_HID) {
        k_work_reschedule(&decide_work, K_MSEC(DECIDE_DELAY_MS));
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(orca_host_os, usb_listener);
ZMK_SUBSCRIPTION(orca_host_os, zmk_usb_conn_state_changed);

/* Bytes 1..: system, layer it started on, number of requests, then the requests themselves. */
void orca_host_os_diag(uint8_t *data) {
    data[1] = host_os;
    data[2] = applied_layer;
    data[3] = asked.count;
    memcpy(&data[4], asked.log, sizeof(asked.log));
    data[31] = zmk_endpoints_selected().transport; /* 0 USB, 1 Bluetooth, 2 2.4 GHz */
}
