/*
 * SPDX-License-Identifier: 0BSD
 *
 * Settings for smooth scrolling and for precise mode, in which the ball moves the cursor slower.
 */
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/keymap.h>

#include "keycode.h"
#include "orca_echo.h"

#define SAVE_DELAY_MS 1500

#define DEFAULT_MOTION                                                                             \
    {                                                                                              \
        .version = ORCA_MOTION_VERSION, .precise_speed = 30, .scroll_smooth = ORCA_SCROLL_SMOOTH,  \
        .glide_time_10 = 40, .glide_start = 12, .glide_end = 3,                                    \
    }

struct orca_motion orca_motion = DEFAULT_MOTION;
static const struct orca_motion defaults = DEFAULT_MOTION;

static bool valid(const struct orca_motion *m) {
    return m->version == ORCA_MOTION_VERSION && IN_RANGE(m->precise_speed, 5, 100) &&
           m->precise_layer < ZMK_KEYMAP_LAYERS_LEN && m->precise_layer_2 < ZMK_KEYMAP_LAYERS_LEN &&
           !(m->scroll_smooth & ~ORCA_SCROLL_ALL) && (!m->glide_time_10 || IN_RANGE(m->glide_time_10, 5, 200)) &&
           IN_RANGE(m->glide_start, 1, 100) && IN_RANGE(m->glide_end, 1, 50);
}

/* ---- Precise mode: while its key is held, or on one of its layers ---- */

static atomic_t keys_down;

int32_t orca_pointer_percent(void) {
    const uint8_t first = orca_motion.precise_layer, second = orca_motion.precise_layer_2;
    const bool precise = atomic_get(&keys_down) > 0 || (first && zmk_keymap_layer_active(first)) ||
                         (second && zmk_keymap_layer_active(second));

    return precise ? orca_motion.precise_speed : 100;
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    atomic_inc(&keys_down);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    atomic_dec(&keys_down);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int init(const struct device *dev) { return 0; }

static const struct behavior_driver_api api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};
DEVICE_DEFINE(orca_precise, ORCA_PRECISE_BEHAVIOR, init, NULL, NULL, NULL, POST_KERNEL,
              CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &api);
static const STRUCT_SECTION_ITERABLE(zmk_behavior_ref, zmk_behavior_orca_precise) = {
    .device = DEVICE_GET(orca_precise),
};

/* ---- Flash ---- */

static int load(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    struct orca_motion stored = defaults;

    if ((len != sizeof(stored) && len != ORCA_MOTION_V1_SIZE) ||
        read_cb(cb_arg, &stored, len) != len) {
        return 0;
    }
    if (len == ORCA_MOTION_V1_SIZE) {
        stored.version = ORCA_MOTION_VERSION;
        stored.glide_time_10 = defaults.glide_time_10;
    }
    if (valid(&stored)) {
        orca_motion = stored;
    }
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcamotion, "orcamotion", NULL, load, NULL, NULL);

void orca_motion_load(void) { settings_load_subtree("orcamotion"); }

static void save_handler(struct k_work *work) {
    settings_save_one("orcamotion/all", &orca_motion, sizeof(orca_motion));
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_handler);

/* ---- Requests from the settings page. The reply replaces the request. ----
 *
 * E4            read: reply E4, 1, then struct orca_motion
 * E5 0 struct   write; byte 1 of the reply is 1 if it was valid
 * E6            back to the defaults
 */
#define COMMAND_READ 0xE4
#define COMMAND_WRITE 0xE5
#define COMMAND_DEFAULTS 0xE6
#define MOTION_AT 2
#define FEATURE_PAD_GLIDE 0x01 /* in the last byte of a reply */
BUILD_ASSERT(MOTION_AT + sizeof(struct orca_motion) < 32);

bool orca_motion_command(uint8_t *data, uint8_t length) {
    struct orca_motion wanted = defaults;
    bool ok = true;

    if (!IN_RANGE(data[0], COMMAND_READ, COMMAND_DEFAULTS)) {
        return false;
    }
    if (data[0] == COMMAND_WRITE) {
        memcpy(&wanted, &data[MOTION_AT], sizeof(wanted));
        ok = valid(&wanted);
    }
    if (data[0] != COMMAND_READ && ok) {
        orca_motion = wanted;
        k_work_reschedule(&save_work, K_MSEC(SAVE_DELAY_MS));
    }
    memset(&data[1], 0, length - 1);
    data[1] = ok;
    data[31] = FEATURE_PAD_GLIDE;
    memcpy(&data[MOTION_AT], &orca_motion, sizeof(orca_motion));
    return true;
}
