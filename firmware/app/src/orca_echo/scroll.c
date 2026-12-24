/*
 * SPDX-License-Identifier: 0BSD
 *
 * Scrolling with the ball. Motion is let out evenly over a few reports instead of in jumps, and a
 * fast roll keeps going for a moment. This works without the high-resolution wheel of the HID
 * standard, which macOS does not handle well.
 */
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

#include "orca_echo.h"
#include "scroll_math.h"

static atomic_t moved_x;
static atomic_t moved_y;
static atomic_t stop_now;
static struct scroll_state state;

static void send_notches(int32_t notches, bool sideways) {
    /* Rolling down scrolls down, which is negative for a wheel. */
    const int32_t sign = (orca_config.flags & ORCA_FLAG_REVERSE_BALL) ? -1 : 1;

    if (notches && sideways) {
        orca_pointer_add_pan(notches * sign);
    } else if (notches) {
        orca_pointer_add_wheel(-notches * sign);
    }
}

static void tick(struct k_work *work) {
    if (atomic_cas(&stop_now, 1, 0)) {
        state = (struct scroll_state){0};
    }
    const int32_t x = atomic_set(&moved_x, 0);
    const int32_t y = atomic_set(&moved_y, 0);
    const int32_t notches =
        scroll_tick(&state, x, y,
                    &(struct scroll_tuning){
                        .step = orca_config.scroll_step,
                        .glide_ms = orca_motion.glide_time_10 * 10,
                        .start = orca_motion.glide_start,
                        .end = orca_motion.glide_end,
                    });

    send_notches(notches, state.sideways);
    if (scroll_busy(&state)) {
        k_work_schedule(k_work_delayable_from_work(work), K_MSEC(SCROLL_TICK_MS));
    }
}
static K_WORK_DELAYABLE_DEFINE(tick_work, tick);

/* One notch for each step moved along whichever axis dominates. */
static void scroll_at_once(int32_t x, int32_t y) {
    static int32_t rest_x;
    static int32_t rest_y;
    const bool sideways = abs(x) > abs(y);
    int32_t *const rest = sideways ? &rest_x : &rest_y;

    *(sideways ? &rest_y : &rest_x) = 0;
    *rest += sideways ? x : y;
    const int32_t notches = *rest / orca_config.scroll_step;

    *rest -= notches * orca_config.scroll_step;
    send_notches(notches, sideways);
}

void orca_ball_scroll(int32_t x, int32_t y) {
    orca_pad_stop();
    if (!(orca_motion.scroll_smooth & ORCA_SCROLL_SMOOTH)) {
        scroll_at_once(x, y);
        return;
    }
    atomic_add(&moved_x, x);
    atomic_add(&moved_y, y);
    k_work_schedule(&tick_work, K_NO_WAIT);
}

bool orca_ball_scroll_stop(void) {
    if (!k_work_delayable_is_pending(&tick_work)) {
        return false;
    }
    atomic_set(&stop_now, 1);
    return true;
}

/* Any key ends the glide, as putting a finger on a touch pad would. */
static int on_key(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev && ev->state) {
        orca_ball_scroll_stop();
        orca_pad_stop();
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(orca_scroll, on_key);
ZMK_SUBSCRIPTION(orca_scroll, zmk_position_state_changed);
