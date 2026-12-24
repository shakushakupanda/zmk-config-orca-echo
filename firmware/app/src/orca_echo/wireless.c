/*
 * SPDX-License-Identifier: 0BSD
 *
 * The slide switch between Bluetooth, cable and 2.4 GHz. The key scan reports it as keys 63
 * and 64; the shared behavior "keychron" does the switching. This does not depend on the keymap,
 * so no keymap can lock the switch out.
 */
#include <zephyr/bluetooth/conn.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>

#include <drivers/behavior.h>
#include <dt-bindings/zmk/keychron.h>
#include <zmk/behavior.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/usb.h>

#include "orca_echo.h"

#define SWITCH_BLUETOOTH 63
#define SWITCH_RADIO 64

/* Long enough for a computer to answer if a cable is connected. */
#define USB_CHECK_MS 8000

uint8_t zmk_usb_power_on(void); /* cable detected; src/behaviors/behavior_keychron.c */

/* USB is always started, as it is the way to install firmware. Without a cable it would only
 * drain the battery. Plugging one in starts it again, and so does moving the switch back. */
static void stop_unused_usb(struct k_work *work) {
    if (zmk_endpoints_selected().transport != ZMK_TRANSPORT_USB && !zmk_usb_power_on() &&
        zmk_usb_get_conn_state() == ZMK_USB_CONN_NONE) {
        zmk_usb_deinit();
    }
}
static K_WORK_DELAYABLE_DEFINE(usb_work, stop_unused_usb);

bool zmk_ble_active_conn_info(struct bt_conn_info *info); /* src/ble.c */
void zmk_ppt_diag(uint8_t *data); /* src/ppt/keyboard_ppt_app.c */

/* Bytes 1..: format, connected, then the interval in steps of 1.25 ms, skipped events, timeout in
 * steps of 10 ms, and what orca_wireless_delay and zmk_ppt_diag tell. */
void orca_wireless_diag(uint8_t *data) {
    struct bt_conn_info info;

    data[1] = 1;
    if (zmk_endpoints_selected().transport == ZMK_TRANSPORT_BLE && zmk_ble_active_conn_info(&info)) {
        data[2] = 1;
        sys_put_le16(info.le.interval, &data[3]);
        sys_put_le16(info.le.latency, &data[5]);
        sys_put_le16(info.le.timeout, &data[7]);
    }
    orca_wireless_delay(&data[9]);
    zmk_ppt_diag(&data[21]);
    data[30] = zmk_endpoints_selected().transport;
}

static int on_switch(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (!ev || (ev->position != SWITCH_BLUETOOTH && ev->position != SWITCH_RADIO)) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    struct zmk_behavior_binding binding = {
        .behavior_dev = "keychron",
        .param1 = ev->position == SWITCH_BLUETOOTH ? MOD_BLE : MOD_PPT,
    };
    struct zmk_behavior_binding_event event = {
        .position = ev->position,
        .timestamp = ev->timestamp,
    };

    if (ev->state) {
        behavior_keymap_binding_pressed(&binding, event);
        k_work_reschedule(&usb_work, K_MSEC(USB_CHECK_MS));
    } else {
        behavior_keymap_binding_released(&binding, event); /* restarts the keyboard */
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(orca_wireless, on_switch);
ZMK_SUBSCRIPTION(orca_wireless, zmk_position_state_changed);
