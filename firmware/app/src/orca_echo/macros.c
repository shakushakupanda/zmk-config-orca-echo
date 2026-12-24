/*
 * SPDX-License-Identifier: 0BSD
 *
 * Macros made on the settings page: up to ORCA_MACROS of them, each a list of steps.
 */
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/matrix.h>

#include "keycode.h"
#include "orca_echo.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define STEPS_MAX 96
#define KEYS_HELD_MAX 8
#define WAITING_MACROS 4
#define SAVE_DELAY_MS 1500

/* A key is down this long, and up as long before the next. */
#define KEY_MS 8
#define WAIT_UNIT_MS 10
#define WAIT_MAX 1000

/* Beyond every key, sensor and combo. */
#define MACRO_POSITION (ZMK_KEYMAP_LEN + 100)

enum step_kind { STEP_TAP, STEP_PRESS, STEP_RELEASE, STEP_WAIT };

/* Also the layout on the raw HID interface and in flash (little-endian). */
struct step {
    uint8_t kind;
    uint16_t value; /* a key of keycode.h below 2000, or a time in steps of 10 ms */
} __packed;

struct macro {
    uint8_t length;
    struct step step[STEPS_MAX];
};

static struct macro macros[ORCA_MACROS];
static uint32_t unsaved;
BUILD_ASSERT(ORCA_MACROS <= 32);

/* ---- Playing: one at a time ---- */

K_MSGQ_DEFINE(orca_macros_waiting, sizeof(uint8_t), WAITING_MACROS, 1);

static struct {
    const struct macro *macro; /* NULL when nothing plays */
    uint8_t next;
    bool key_down; /* the step at next is a tap whose key is down */
    uint8_t held_count;
    uint16_t held[KEYS_HELD_MAX];
} playing;

static void play_next_step(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(play_work, play_next_step);

static void set_key(uint16_t code, bool down) {
    struct zmk_behavior_binding binding;
    struct zmk_behavior_binding_event event = {
        .position = MACRO_POSITION,
        .timestamp = k_uptime_get(),
    };

    if (!orca_code_to_binding(code, &binding)) {
        return;
    }
    if (down) {
        behavior_keymap_binding_pressed(&binding, event);
    } else {
        behavior_keymap_binding_released(&binding, event);
    }
}

static void hold(uint16_t code) {
    if (playing.held_count < KEYS_HELD_MAX) {
        playing.held[playing.held_count++] = code;
        set_key(code, true);
    }
}

static void let_go(uint16_t code) {
    for (int i = 0; i < playing.held_count; i++) {
        if (playing.held[i] == code) {
            playing.held_count--;
            memmove(&playing.held[i], &playing.held[i + 1],
                    (playing.held_count - i) * sizeof(playing.held[0]));
            set_key(code, false);
            return;
        }
    }
}

/* Never leaves a key down, whatever the steps were. */
static void finish(void) {
    if (playing.macro && playing.key_down) {
        set_key(playing.macro->step[playing.next].value, false);
    }
    while (playing.held_count) {
        set_key(playing.held[--playing.held_count], false);
    }
    playing.macro = NULL;
    playing.key_down = false;
}

static void play_next_step(struct k_work *work) {
    if (!playing.macro) {
        uint8_t index;

        if (k_msgq_get(&orca_macros_waiting, &index, K_NO_WAIT)) {
            return;
        }
        playing.macro = &macros[index];
        playing.next = 0;
    }
    if (playing.next >= playing.macro->length) {
        finish();
        k_work_schedule(&play_work, K_MSEC(KEY_MS)); /* the next one, if any */
        return;
    }
    const struct step *step = &playing.macro->step[playing.next];
    uint32_t delay = KEY_MS;

    switch (step->kind) {
    case STEP_TAP:
        set_key(step->value, !playing.key_down);
        playing.key_down = !playing.key_down;
        break;
    case STEP_PRESS:
        hold(step->value);
        break;
    case STEP_RELEASE:
        let_go(step->value);
        break;
    case STEP_WAIT:
        delay = step->value * WAIT_UNIT_MS;
        break;
    }
    if (!playing.key_down) {
        playing.next++;
    }
    k_work_schedule(&play_work, K_MSEC(delay));
}

static void play(uint8_t index) {
    if (index < ORCA_MACROS && macros[index].length &&
        !k_msgq_put(&orca_macros_waiting, &index, K_NO_WAIT)) {
        k_work_schedule(&play_work, K_NO_WAIT);
    }
}

/* Called by the macro behavior of the keymap file, zm_ma. */
void dynamic_keymap_macro_send(uint8_t index) { play(index); }

static void stop(void) {
    k_msgq_purge(&orca_macros_waiting);
    k_work_cancel_delayable(&play_work);
    finish();
}

/* ---- Flash: one record for each macro, only the steps in use ---- */

static void save_handler(struct k_work *work) {
    char name[16];

    for (int i = 0; i < ORCA_MACROS; i++) {
        if (!(unsaved & BIT(i))) {
            continue;
        }
        snprintk(name, sizeof(name), "orcamacro/%d", i);

        const int err =
            macros[i].length
                ? settings_save_one(name, macros[i].step, macros[i].length * sizeof(struct step))
                : settings_delete(name);
        if (err) {
            LOG_ERR("Macro %d not saved (%d)", i, err);
        } else {
            unsaved &= ~BIT(i);
        }
    }
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_handler);

static bool valid(const struct step *step) {
    struct zmk_behavior_binding binding;

    if (step->kind == STEP_WAIT) {
        return IN_RANGE(step->value, 1, WAIT_MAX);
    }
    return step->kind < STEP_WAIT && step->value > ORCA_CODE_THROUGH &&
           step->value < ORCA_CODE_SINGLE_END && orca_code_to_binding(step->value, &binding);
}

static int load_macro(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    char *end;
    const unsigned long index = strtoul(name, &end, 10);

    if (end == name || index >= ORCA_MACROS || len > sizeof(macros[0].step) ||
        len % sizeof(struct step)) {
        return 0;
    }
    struct macro *macro = &macros[index];

    if (read_cb(cb_arg, macro->step, len) != len) {
        return 0;
    }
    const int count = len / sizeof(struct step);

    for (int i = 0; i < count; i++) {
        if (!valid(&macro->step[i])) {
            return 0;
        }
    }
    macro->length = count;
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcamacro, "orcamacro", NULL, load_macro, NULL, NULL);

void orca_macro_load(void) { settings_load_subtree("orcamacro"); }

/* ---- Requests from the settings page. The reply replaces the request. ----
 *
 * DD n first       read: reply DD, n, first, number of steps, then up to 9 steps
 * DD FF            limits: reply DD, FF, number of macros, steps in each
 * DE n first count write up to 9 steps to a draft; count 0 makes the first steps of it macro n
 * DF n             play
 */
#define COMMAND_READ 0xDD
#define COMMAND_WRITE 0xDE
#define COMMAND_PLAY 0xDF
#define LIMITS 0xFF
#define STEPS_AT 4
#define STEPS_PER_PACKET 9
BUILD_ASSERT(STEPS_AT + STEPS_PER_PACKET * sizeof(struct step) <= 32);

static struct step draft[STEPS_MAX];

static bool write_steps(uint8_t *data) {
    const uint8_t index = data[1], first = data[2], count = data[3];

    if (count > STEPS_PER_PACKET || first + count > STEPS_MAX) {
        return false;
    }
    if (count) {
        memcpy(&draft[first], &data[STEPS_AT], count * sizeof(struct step));
        return true;
    }
    for (int i = 0; i < first; i++) {
        if (!valid(&draft[i])) {
            return false;
        }
    }
    stop();
    memcpy(macros[index].step, draft, first * sizeof(struct step));
    macros[index].length = first;
    unsaved |= BIT(index);
    k_work_reschedule(&save_work, K_MSEC(SAVE_DELAY_MS));
    return true;
}

bool orca_macro_command(uint8_t *data, uint8_t length) {
    if (!IN_RANGE(data[0], COMMAND_READ, COMMAND_PLAY)) {
        return false;
    }
    const uint8_t index = data[1], first = data[2];

    if (data[0] == COMMAND_READ && index == LIMITS) {
        data[2] = ORCA_MACROS;
        data[3] = STEPS_MAX;
        return true;
    }
    if (index >= ORCA_MACROS) {
        return false;
    }
    switch (data[0]) {
    case COMMAND_WRITE:
        return write_steps(data);
    case COMMAND_PLAY:
        play(index);
        return true;
    }
    memset(&data[3], 0, length - 3);
    data[3] = macros[index].length;
    if (first < macros[index].length) {
        memcpy(&data[STEPS_AT], &macros[index].step[first],
               MIN(macros[index].length - first, STEPS_PER_PACKET) * sizeof(struct step));
    }
    return true;
}
