/*
 * SPDX-License-Identifier: 0BSD
 *
 * Keys that send one thing to Windows and another to a Mac, such as Ctrl+C and Command+C. The
 * settings page keeps the pairs; code 7D00 + n on a key or combo is pair n.
 */
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include "keycode.h"
#include "orca_echo.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define SAVE_DELAY_MS 1500

/* Also the layout on the raw HID interface and in flash (little-endian). */
struct pair {
    uint16_t windows;
    uint16_t apple;
} __packed;

static struct pair pairs[ORCA_OS_KEYS];

/* What each pair sent when it went down, so that the same key goes up again. */
static uint16_t down[ORCA_OS_KEYS];

static int send(uint16_t code, struct zmk_behavior_binding_event event, bool pressed) {
    struct zmk_behavior_binding binding;

    if (code == ORCA_CODE_NONE || !orca_code_to_binding(code, &binding)) {
        return ZMK_BEHAVIOR_OPAQUE;
    }
    return pressed ? behavior_keymap_binding_pressed(&binding, event)
                   : behavior_keymap_binding_released(&binding, event);
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    const uint32_t index = binding->param1;

    if (index >= ORCA_OS_KEYS) {
        return -EINVAL;
    }
    down[index] = orca_host_is_apple() ? pairs[index].apple : pairs[index].windows;
    return send(down[index], event, true);
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    const uint32_t index = binding->param1;

    return index < ORCA_OS_KEYS ? send(down[index], event, false) : -EINVAL;
}

static int init(const struct device *dev) { return 0; }

static const struct behavior_driver_api api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};
DEVICE_DEFINE(orca_os_key, ORCA_OS_KEY_BEHAVIOR, init, NULL, NULL, NULL, POST_KERNEL,
              CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &api);
static const STRUCT_SECTION_ITERABLE(zmk_behavior_ref, zmk_behavior_orca_os_key) = {
    .device = DEVICE_GET(orca_os_key),
};

/* ---- Flash ---- */

static bool valid(uint16_t code) {
    struct zmk_behavior_binding binding;

    return code == ORCA_CODE_NONE || (code > ORCA_CODE_THROUGH && code < ORCA_CODE_SINGLE_END &&
                                      orca_code_to_binding(code, &binding));
}

static int load(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (len != sizeof(pairs) || read_cb(cb_arg, pairs, sizeof(pairs)) != sizeof(pairs)) {
        return 0;
    }
    for (int i = 0; i < ORCA_OS_KEYS; i++) {
        if (!valid(pairs[i].windows) || !valid(pairs[i].apple)) {
            pairs[i] = (struct pair){0};
        }
    }
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcaoskeys, "orcaoskeys", NULL, load, NULL, NULL);

void orca_os_keys_load(void) { settings_load_subtree("orcaoskeys"); }

static void save_handler(struct k_work *work) {
    const int err = settings_save_one("orcaoskeys/all", pairs, sizeof(pairs));

    if (err) {
        LOG_ERR("Keys by system not saved (%d)", err);
    }
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_handler);

/* ---- Requests from the settings page. The reply replaces the request. ----
 *
 * E0 first              read: reply E0, first, number of pairs, 0, then up to 7 pairs
 * E1 n windows apple    write pair n
 */
#define COMMAND_READ 0xE0
#define COMMAND_WRITE 0xE1
#define PAIRS_AT 4
#define PAIRS_PER_PACKET 7
BUILD_ASSERT(PAIRS_AT + PAIRS_PER_PACKET * sizeof(struct pair) <= 32);

bool orca_os_keys_command(uint8_t *data, uint8_t length) {
    const uint8_t first = data[1];

    if (!IN_RANGE(data[0], COMMAND_READ, COMMAND_WRITE) || first >= ORCA_OS_KEYS) {
        return false;
    }
    if (data[0] == COMMAND_READ) {
        memset(&data[2], 0, length - 2);
        data[2] = ORCA_OS_KEYS;
        memcpy(&data[PAIRS_AT], &pairs[first],
               MIN(ORCA_OS_KEYS - first, PAIRS_PER_PACKET) * sizeof(struct pair));
        return true;
    }
    const uint16_t windows = sys_get_le16(&data[2]), apple = sys_get_le16(&data[4]);

    if (!valid(windows) || !valid(apple)) {
        return false;
    }
    pairs[first] = (struct pair){.windows = windows, .apple = apple};
    k_work_reschedule(&save_work, K_MSEC(SAVE_DELAY_MS));
    return true;
}
