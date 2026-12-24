/*
 * SPDX-License-Identifier: 0BSD
 *
 * Mouse actions on keys: buttons, wheel and moving the pointer. The numbers are in keycode.h.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/mouse_button_state_changed.h>
#include <zmk/hid.h>

#include "keycode.h"
#include "orca_echo.h"

#define WHEEL_FIRST_REPEAT_MS 300
#define WHEEL_REPEAT_MS 50
#define POINTER_STEP_MS 10
#define POINTER_SPEED_MIN 2
#define POINTER_SPEED_MAX 14
#define POINTER_STEPS_PER_SPEED 6 /* speeds up by one after this many steps */

#define HELD(code) BIT((code)-ORCA_CODE_POINTER_UP)
#define ALL_POINTER                                                                                \
    (HELD(ORCA_CODE_POINTER_UP) | HELD(ORCA_CODE_POINTER_DOWN) | HELD(ORCA_CODE_POINTER_LEFT) |    \
     HELD(ORCA_CODE_POINTER_RIGHT))
#define ALL_WHEEL                                                                                  \
    (HELD(ORCA_CODE_WHEEL_UP) | HELD(ORCA_CODE_WHEEL_DOWN) | HELD(ORCA_CODE_WHEEL_LEFT) |          \
     HELD(ORCA_CODE_WHEEL_RIGHT))

static uint32_t held;
static uint32_t pointer_steps;

/* 1, -1 or 0 when neither or both are held. */
static int direction(uint16_t plus, uint16_t minus) {
    return !!(held & HELD(plus)) - !!(held & HELD(minus));
}

static void turn_wheel(void) {
    const int vertical = direction(ORCA_CODE_WHEEL_UP, ORCA_CODE_WHEEL_DOWN);
    const int sideways = direction(ORCA_CODE_WHEEL_RIGHT, ORCA_CODE_WHEEL_LEFT);

    if (vertical) {
        orca_pointer_add_wheel(vertical);
    }
    if (sideways) {
        orca_pointer_add_pan(sideways);
    }
}

static void wheel_repeat(struct k_work *work) {
    if (held & ALL_WHEEL) {
        turn_wheel();
        k_work_schedule(k_work_delayable_from_work(work), K_MSEC(WHEEL_REPEAT_MS));
    }
}
static K_WORK_DELAYABLE_DEFINE(wheel_work, wheel_repeat);

static void pointer_step(struct k_work *work) {
    if (!(held & ALL_POINTER)) {
        pointer_steps = 0;
        return;
    }
    const int speed =
        MIN(POINTER_SPEED_MIN + pointer_steps / POINTER_STEPS_PER_SPEED, POINTER_SPEED_MAX);

    pointer_steps++;
    orca_pointer_move(speed * direction(ORCA_CODE_POINTER_RIGHT, ORCA_CODE_POINTER_LEFT),
                      speed * direction(ORCA_CODE_POINTER_DOWN, ORCA_CODE_POINTER_UP));
    k_work_schedule(k_work_delayable_from_work(work), K_MSEC(POINTER_STEP_MS));
}
static K_WORK_DELAYABLE_DEFINE(pointer_work, pointer_step);

static int on_mouse_key(const zmk_event_t *eh) {
    const struct zmk_mouse_button_state_changed *ev = as_zmk_mouse_button_state_changed(eh);

    if (!ev) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    const uint16_t code = ev->buttons;

    if (IN_RANGE(code, ORCA_CODE_BUTTON_1, ORCA_CODE_BUTTON_8)) {
        const zmk_mouse_button_t button = code - ORCA_CODE_BUTTON_1;

        if (button < ZMK_HID_MOUSE_NUM_BUTTONS) {
            ev->state ? zmk_hid_mouse_button_press(button) : zmk_hid_mouse_button_release(button);
            zmk_endpoints_send_mouse_report();
        }
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (!IN_RANGE(code, ORCA_CODE_POINTER_UP, ORCA_CODE_WHEEL_RIGHT)) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    WRITE_BIT(held, code - ORCA_CODE_POINTER_UP, ev->state);
    if (!ev->state) {
        return ZMK_EV_EVENT_BUBBLE; /* the repeats stop by themselves */
    }
    if (HELD(code) & ALL_WHEEL) {
        turn_wheel();
        k_work_reschedule(&wheel_work, K_MSEC(WHEEL_FIRST_REPEAT_MS));
    } else {
        k_work_schedule(&pointer_work, K_NO_WAIT);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(orca_mouse_keys, on_mouse_key);
ZMK_SUBSCRIPTION(orca_mouse_keys, zmk_mouse_button_state_changed);
