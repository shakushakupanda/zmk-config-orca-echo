/*
 * SPDX-License-Identifier: 0BSD
 *
 * Lets the page glide on after a swipe on a touch pad, with the same settings as for the ball.
 */
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include "orca_echo.h"
#include "pad_math.h"

/* The left half only sends notches and never tells that the finger left, so a gap after a fast
 * swipe stands for it. A finger that slows down first is too slow to count. */
#define LEFT_GAP_MS 40
#define LEFT_SLOWEST 20 /* notches a second */

static struct pad_state pads[2]; /* right, left */
static struct k_spinlock lock;

static struct scroll_tuning tuning(bool left) {
    const bool off = orca_motion.scroll_smooth & ORCA_SCROLL_PADS_STOP;

    return (struct scroll_tuning){
        .glide_ms = off ? 0 : orca_motion.glide_time_10 * 10,
        .start = left ? MAX(orca_motion.glide_start, LEFT_SLOWEST) : orca_motion.glide_start,
        .end = orca_motion.glide_end,
    };
}

static void tick(struct k_work *work) {
    bool busy = false;

    for (int i = 0; i < ARRAY_SIZE(pads); i++) {
        const struct scroll_tuning t = tuning(i);
        const k_spinlock_key_t key = k_spin_lock(&lock);
        const int32_t notches = pads[i].speed ? pad_tick(&pads[i], &t) : 0;

        busy |= pads[i].speed != 0;
        k_spin_unlock(&lock, key);
        if (notches) {
            orca_touch_scroll(notches, i);
        }
    }
    if (busy) {
        k_work_schedule(k_work_delayable_from_work(work), K_MSEC(SCROLL_TICK_MS));
    }
}
static K_WORK_DELAYABLE_DEFINE(tick_work, tick);

void orca_pad_let_go(bool left) {
    const struct scroll_tuning t = tuning(left);
    const k_spinlock_key_t key = k_spin_lock(&lock);
    const bool glides = pad_let_go(&pads[left], &t);

    k_spin_unlock(&lock, key);
    if (glides) {
        k_work_schedule(&tick_work, K_MSEC(SCROLL_TICK_MS));
    }
}

static void left_gap(struct k_work *work) { orca_pad_let_go(true); }
static K_WORK_DELAYABLE_DEFINE(left_gap_work, left_gap);

void orca_pad_moved(int32_t notches, bool left) {
    const k_spinlock_key_t key = k_spin_lock(&lock);

    pads[!left].speed = 0;
    pad_moved(&pads[left], notches, k_uptime_get_32());
    k_spin_unlock(&lock, key);
    orca_ball_scroll_stop();
    orca_touch_scroll(notches, left);
    if (left) {
        k_work_reschedule(&left_gap_work, K_MSEC(LEFT_GAP_MS));
    }
}

/* True if a glide was going on. */
bool orca_pad_stop(void) {
    const k_spinlock_key_t key = k_spin_lock(&lock);
    const bool gliding = pads[0].speed || pads[1].speed;

    pads[0].speed = pads[1].speed = 0;
    k_spin_unlock(&lock, key);
    return gliding;
}
