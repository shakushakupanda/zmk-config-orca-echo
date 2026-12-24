/*
 * SPDX-License-Identifier: 0BSD
 *
 * Pointer and touch pad settings, changeable over raw HID and kept in flash.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

#include "keycode.h"
#include "orca_echo.h"

#define COMMAND_READ 0xD4
#define COMMAND_WRITE 0xD5
#define COMMAND_DEFAULTS 0xD6

#define COMMAND_STATE 0xD7
#define COMMAND_READ_FLAVOR 0xD8
#define COMMAND_WRITE_FLAVOR 0xD9

#define FLAVOR_MAX 4 /* flavor + 1 */
#define FLAVORS_PER_REPLY 28

/* Told to the settings page in the last byte of a settings reply. */
#define FEATURE_MOUSE_HOLD 0x01 /* mouse buttons may have a hold action */

#define LOAD_DELAY_MS 500
#define SAVE_DELAY_MS 1500

#define DEFAULT_CONFIG                                                                             \
    {                                                                                              \
        .version = ORCA_CONFIG_VERSION,                                                            \
        .cpi_100 = 16,                                                                             \
        .touch_speed_r = 1,                                                                        \
        .touch_speed_l = 2,                                                                        \
        .flags = ORCA_FLAG_TAP_L,                                                                  \
        .scroll_layer = 6,                                                                         \
        .scroll_step = 40,                                                                         \
        .mouse_timeout_50 = 12,                                                                    \
        .mouse_threshold = 10,                                                                     \
        .mod_tap_flavor = 1,                                                                       \
        .mod_tap_term = 20,                                                                        \
        .layer_tap_flavor = 1,                                                                     \
        .layer_tap_term = 20,                                                                      \
        .quick_tap = 20,                                                                           \
        .wheel_up = ORCA_CODE_VOLUME_UP,                                                             \
        .wheel_down = ORCA_CODE_VOLUME_DOWN,                                                         \
        .scroll_layer_2 = 7,                                                                       \
        .os_layer = {[ORCA_HOST_UNKNOWN] = ORCA_KEEP_LAYER,                                        \
                     [ORCA_HOST_WINDOWS] = 0,                                                      \
                     [ORCA_HOST_MAC] = 1,                                                          \
                     [ORCA_HOST_LINUX] = 0},                                                       \
        .bluetooth_layer = {ORCA_LAYER_BY_HOST, ORCA_LAYER_BY_HOST, ORCA_LAYER_BY_HOST},           \
        .radio_layer = ORCA_KEEP_LAYER,                                                            \
    }

static const struct orca_config defaults = DEFAULT_CONFIG;
struct orca_config orca_config = DEFAULT_CONFIG;

/* Flavor of single keys, by position: 0 follows the setting above, else flavor + 1. */
static uint8_t key_flavor[ORCA_KEYS];

void behavior_hold_tap_tune(const char *behavior, int flavor, int tapping_term_ms, int quick_tap_ms,
                            int require_prior_idle_ms);

static bool layer_choice_valid(uint8_t layer) {
    return layer < ZMK_KEYMAP_LAYERS_LEN || layer == ORCA_KEEP_LAYER;
}

static bool config_valid(const struct orca_config *c) {
    for (int i = 0; i < ORCA_HOST_COUNT; i++) {
        if (!layer_choice_valid(c->os_layer[i])) {
            return false;
        }
    }
    for (int i = 0; i < ORCA_BLUETOOTH_SLOTS; i++) {
        if (!layer_choice_valid(c->bluetooth_layer[i]) &&
            c->bluetooth_layer[i] != ORCA_LAYER_BY_HOST) {
            return false;
        }
    }
    if (!layer_choice_valid(c->radio_layer)) {
        return false;
    }
    return c->version == ORCA_CONFIG_VERSION && IN_RANGE(c->cpi_100, 2, 32) &&
           IN_RANGE(c->angle, -45, 45) && c->touch_speed_r <= 4 && c->touch_speed_l <= 4 &&
           !(c->flags & ~ORCA_FLAG_ALL) && c->scroll_layer < ZMK_KEYMAP_LAYERS_LEN &&
           IN_RANGE(c->scroll_step, 4, 200) && c->mouse_layer < ZMK_KEYMAP_LAYERS_LEN &&
           (!c->mouse_layer || c->mouse_layer != c->scroll_layer) &&
           IN_RANGE(c->mouse_timeout_50, 2, 100) && IN_RANGE(c->mouse_threshold, 1, 200) &&
           c->mod_tap_flavor <= 3 && IN_RANGE(c->mod_tap_term, 5, 100) &&
           c->layer_tap_flavor <= 3 && IN_RANGE(c->layer_tap_term, 5, 100) &&
           c->quick_tap <= 100 && c->prior_idle <= 100 &&
           c->scroll_layer_2 < ZMK_KEYMAP_LAYERS_LEN &&
           (!c->mouse_layer || c->mouse_layer != c->scroll_layer_2) &&
           c->mod_tap_quick_tap <= 100;
}

/* Set once the settings in flash were read. */
static bool loaded;
bool orca_config_ready(void) { return loaded; }

static void config_apply(const struct orca_config *fresh) {
    orca_config = *fresh;
    orca_trackball_config_changed();
    orca_link_config_changed();
    if (loaded) {
        orca_host_os_config_changed();
    }
    static const char *const mod_taps[] = {"mod_tap", "mod_tap_mouse"};
    static const char *const layer_taps[] = {"layer_tap", "layer_tap_mouse"};

    for (int i = 0; i < ARRAY_SIZE(mod_taps); i++) {
        behavior_hold_tap_tune(mod_taps[i], fresh->mod_tap_flavor, fresh->mod_tap_term * 10,
                               fresh->mod_tap_quick_tap * 10, fresh->prior_idle * 10);
        behavior_hold_tap_tune(layer_taps[i], fresh->layer_tap_flavor, fresh->layer_tap_term * 10,
                               fresh->quick_tap * 10, fresh->prior_idle * 10);
    }
}

/* Called by the hold-tap behavior on every press. */
int behavior_hold_tap_flavor(const char *behavior, uint32_t position, int configured) {
    if (position < ORCA_KEYS && key_flavor[position] &&
        (!strncmp(behavior, "mod_tap", 7) || !strncmp(behavior, "layer_tap", 9))) {
        return key_flavor[position] - 1;
    }
    return configured;
}

static int config_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "flavor2", NULL)) {
        uint8_t stored[ORCA_KEYS];

        if (len == sizeof(stored) && read_cb(cb_arg, stored, sizeof(stored)) == sizeof(stored)) {
            for (int i = 0; i < ORCA_KEYS; i++) {
                key_flavor[i] = stored[i] <= FLAVOR_MAX ? stored[i] : 0;
            }
        }
        return 0;
    }
    if (!settings_name_steq(name, "pointer", NULL)) {
        return -ENOENT;
    }
    struct orca_config stored = defaults;
    if (len != sizeof(stored) && len != ORCA_CONFIG_V1_SIZE && len != ORCA_CONFIG_V2_SIZE &&
        len != ORCA_CONFIG_V3_SIZE && len != ORCA_CONFIG_V4_SIZE) {
        return 0;
    }
    if (read_cb(cb_arg, &stored, len) != len) {
        return 0;
    }
    if (len == ORCA_CONFIG_V3_SIZE || len == ORCA_CONFIG_V4_SIZE) {
        stored.version = ORCA_CONFIG_VERSION;
        len = sizeof(stored);
    }
    /* Versions 1 and 2 belong to another keymap, so what depends on its layers and hold-taps
     * starts from the defaults. The feel of the ball, pads and wheel is kept. */
    if (len != sizeof(stored)) {
        stored.version = ORCA_CONFIG_VERSION;
        stored.scroll_layer = defaults.scroll_layer;
        stored.mouse_layer = defaults.mouse_layer;
        stored.mod_tap_flavor = defaults.mod_tap_flavor;
        stored.mod_tap_term = defaults.mod_tap_term;
        stored.layer_tap_flavor = defaults.layer_tap_flavor;
        stored.layer_tap_term = defaults.layer_tap_term;
        stored.quick_tap = defaults.quick_tap;
        stored.prior_idle = defaults.prior_idle;
    }
    if (config_valid(&stored)) {
        config_apply(&stored);
    }
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orca, "orca", NULL, config_set, NULL, NULL);

static void load_handler(struct k_work *work) {
    config_apply(&defaults);
    if (!settings_subsys_init()) {
        settings_load_subtree("orca");
        orca_keymap_load();
        orca_macro_load();
        orca_os_keys_load();
        orca_motion_load();
        orca_combo_load();
        orca_host_os_load();
    }
    loaded = true;
}
static K_WORK_DELAYABLE_DEFINE(load_work, load_handler);

static void save_handler(struct k_work *work) {
    settings_save_one("orca/pointer", &orca_config, sizeof(orca_config));
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_handler);

static void save_flavor_handler(struct k_work *work) {
    settings_save_one("orca/flavor2", key_flavor, sizeof(key_flavor));
}
static K_WORK_DELAYABLE_DEFINE(save_flavor_work, save_flavor_handler);

static int config_init(void) {
    k_work_schedule(&load_work, K_MSEC(LOAD_DELAY_MS));
    return 0;
}
SYS_INIT(config_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* ---- Left thumb wheel ---- */

#define WHEEL_POSITION (ZMK_KEYMAP_LEN + 99) /* beyond every key, sensor and combo */
#define WHEEL_KEY_MS 8    /* down this long, and up as long before the next */
#define WHEEL_MAX_TAPS 8

static atomic_t wheel_taps; /* still to send, negative for the other direction */

static void wheel_tap(struct k_work *work) {
    static struct zmk_behavior_binding binding;
    static bool down;
    struct zmk_behavior_binding_event event = {
        .position = WHEEL_POSITION,
        .timestamp = k_uptime_get(),
    };

    if (down) {
        down = false;
        behavior_keymap_binding_released(&binding, event);
    } else {
        const int32_t taps = atomic_get(&wheel_taps);

        if (!taps) {
            return;
        }
        atomic_add(&wheel_taps, taps > 0 ? -1 : 1);
        if (orca_code_to_binding(taps > 0 ? orca_config.wheel_up : orca_config.wheel_down,
                                 &binding)) {
            down = true;
            behavior_keymap_binding_pressed(&binding, event);
        }
    }
    k_work_schedule(k_work_delayable_from_work(work), K_MSEC(WHEEL_KEY_MS));
}
static K_WORK_DELAYABLE_DEFINE(wheel_work, wheel_tap);

void orca_wheel_turn(int32_t notches) {
    const uint8_t keycode = notches > 0 ? orca_config.wheel_up : orca_config.wheel_down;
    const int32_t count = MIN(abs(notches), WHEEL_MAX_TAPS);

    switch (keycode) {
    case ORCA_CODE_NONE:
        return;
    case ORCA_CODE_WHEEL_UP:
    case ORCA_CODE_WHEEL_DOWN:
        orca_pointer_add_wheel(keycode == ORCA_CODE_WHEEL_UP ? count : -count);
        return;
    case ORCA_CODE_WHEEL_LEFT:
    case ORCA_CODE_WHEEL_RIGHT:
        orca_pointer_add_pan(keycode == ORCA_CODE_WHEEL_RIGHT ? count : -count);
        return;
    }
    const int32_t waiting = atomic_get(&wheel_taps);

    /* Turning back drops what is left of the other direction. */
    atomic_set(&wheel_taps,
               CLAMP((waiting > 0) == (notches > 0) ? waiting + notches : notches, -WHEEL_MAX_TAPS,
                     WHEEL_MAX_TAPS));
    k_work_schedule(&wheel_work, K_NO_WAIT);
}

/* ---- Pressed keys, shown live by the settings page ---- */

static uint8_t pressed[ORCA_KEYS / 8];

static int state_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev && ev->position < ORCA_KEYS) {
        WRITE_BIT(pressed[ev->position / 8], ev->position % 8, ev->state);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(orca_state, state_listener);
ZMK_SUBSCRIPTION(orca_state, zmk_position_state_changed);

/* ---- Raw HID ---- */

static void flavor_command(uint8_t *data) {
    if (data[0] == COMMAND_WRITE_FLAVOR) {
        const bool accepted = data[1] < ORCA_KEYS && data[2] <= FLAVOR_MAX;

        if (accepted) {
            key_flavor[data[1]] = data[2];
            k_work_reschedule(&save_flavor_work, K_MSEC(SAVE_DELAY_MS));
        }
        data[3] = accepted;
        return;
    }
    const uint8_t first = data[1];

    memset(&data[2], 0, 30);
    for (int i = 0; i < FLAVORS_PER_REPLY && first + i < ORCA_KEYS; i++) {
        data[4 + i] = key_flavor[first + i];
    }
}

/* Reply: command, 1 if accepted, then the settings now in force. */
void orca_config_command(uint8_t *data) {
    if (data[0] == COMMAND_STATE) {
        memset(&data[1], 0, 31);
        memcpy(&data[1], pressed, sizeof(pressed));
        sys_put_le32(zmk_keymap_layer_state(), &data[8]);
        return;
    }
    if (data[0] == COMMAND_READ_FLAVOR || data[0] == COMMAND_WRITE_FLAVOR) {
        flavor_command(data);
        return;
    }
    struct orca_config fresh = defaults;
    bool accepted = true;

    if (data[0] == COMMAND_WRITE) {
        memcpy(&fresh, &data[2], sizeof(fresh));
        accepted = config_valid(&fresh);
    }
    if (data[0] != COMMAND_READ && accepted) {
        config_apply(&fresh);
        k_work_reschedule(&save_work, K_MSEC(SAVE_DELAY_MS));
    }
    memset(&data[1], 0, 31);
    data[1] = accepted;
    memcpy(&data[2], &orca_config, sizeof(orca_config));
    data[31] = FEATURE_MOUSE_HOLD;
}
