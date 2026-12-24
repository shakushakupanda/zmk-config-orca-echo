/* SPDX-License-Identifier: 0BSD */
#pragma once

/* The arithmetic of pad_glide.c, apart from the firmware so that it can be tested on a computer. */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "scroll_math.h"

#define PAD_HISTORY 4        /* readings that tell the speed */
#define PAD_GESTURE_MS 150   /* a longer pause starts a new swipe */
#define PAD_FASTEST 150      /* notches a second */

struct pad_state {
    struct {
        uint32_t at;
        int32_t notches;
    } past[PAD_HISTORY]; /* newest first */
    uint8_t count;
    int32_t speed; /* of the glide, notches a second in fractions; 0 when not gliding */
    int32_t rest;  /* less than a notch, in fractions of a thousandth */
};

static inline void pad_moved(struct pad_state *p, int32_t notches, uint32_t now) {
    if (p->count && (now - p->past[0].at > PAD_GESTURE_MS || (notches > 0) != (p->past[0].notches > 0))) {
        p->count = 0;
    }
    for (int i = PAD_HISTORY - 1; i > 0; i--) {
        p->past[i] = p->past[i - 1];
    }
    p->past[0].at = now;
    p->past[0].notches = notches;
    if (p->count < PAD_HISTORY) {
        p->count++;
    }
    p->speed = p->rest = 0;
}

/* Speed over the last readings, 0 if they are too few to tell. The first only marks the time. */
static inline int32_t pad_speed(const struct pad_state *p) {
    int32_t sum = 0;

    if (p->count < PAD_HISTORY) {
        return 0;
    }
    for (int i = 0; i < PAD_HISTORY - 1; i++) {
        sum += p->past[i].notches;
    }
    const uint32_t time = p->past[0].at - p->past[PAD_HISTORY - 1].at;
    const int32_t speed = sum * 1000 / (int32_t)(time ? time : 1);

    return speed > PAD_FASTEST ? PAD_FASTEST : speed < -PAD_FASTEST ? -PAD_FASTEST : speed;
}

/* The finger left. True if the page goes on. */
static inline bool pad_let_go(struct pad_state *p, const struct scroll_tuning *t) {
    const int32_t speed = pad_speed(p);

    p->count = 0;
    p->speed = t->glide_ms && abs(speed) >= t->start ? speed * SCROLL_ONE : 0;
    p->rest = 0;
    return p->speed != 0;
}

/* The notches of a tick of SCROLL_TICK_MS. */
static inline int32_t pad_tick(struct pad_state *p, const struct scroll_tuning *t) {
    if (!t->glide_ms) {
        p->speed = 0;
        return 0;
    }
    p->speed = (int32_t)((int64_t)p->speed * scroll_keep(t->glide_ms) / 65536);
    if (abs(p->speed) < t->end * SCROLL_ONE) {
        p->speed = 0;
        return 0;
    }
    p->rest += p->speed * SCROLL_TICK_MS;
    const int32_t notches = p->rest / (1000 * SCROLL_ONE);

    p->rest -= notches * 1000 * SCROLL_ONE;
    return notches;
}
