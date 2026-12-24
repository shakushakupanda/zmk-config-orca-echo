/* SPDX-License-Identifier: 0BSD */
#pragma once

/* The arithmetic of scroll.c, apart from the firmware so that it can be tested on a computer. */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define SCROLL_ONE 256      /* fractions of a sensor count */
#define SCROLL_SPREAD 4     /* a quarter of what is left goes out at each tick */
#define SCROLL_TICK_MS 8

struct scroll_state {
    int32_t left;   /* moved but not sent */
    int32_t rest;   /* sent out, less than a notch */
    int32_t glide;  /* counts for each tick, signed; 0 when not gliding */
    int32_t recent_x, recent_y; /* fading averages, to tell the direction */
    bool sideways;
};

struct scroll_tuning {
    int32_t step;     /* counts for a notch */
    int32_t glide_ms; /* until 37 % of the speed is left, at least 50; 0 for no glide */
    int32_t start;    /* notches a second from which it glides */
    int32_t end;      /* and at which it stops */
};

/* Counts for each tick, in fractions, at a speed in notches a second. */
static inline int32_t scroll_speed(const struct scroll_tuning *t, int32_t notches) {
    return (int32_t)((int64_t)t->step * SCROLL_ONE * notches * SCROLL_TICK_MS / 1000);
}

/* What is left of the speed after a tick, of 65536: the start of the series for exp(-tick / time),
 * which is right to 0.01 % for 50 ms and more. */
static inline int32_t scroll_keep(int32_t glide_ms) {
    const int64_t x = 65536 * SCROLL_TICK_MS / glide_ms;

    return (int32_t)(65536 - x + x * x / 131072 - x * x / 65536 * x / 393216);
}

static inline bool scroll_busy(const struct scroll_state *s) {
    return s->left || s->glide || s->recent_x || s->recent_y;
}

/* Returns the notches to send now. */
static inline int32_t scroll_tick(struct scroll_state *s, int32_t x, int32_t y,
                                  const struct scroll_tuning *t) {
    s->recent_x = s->recent_x * 7 / 8 + abs(x) * SCROLL_ONE;
    s->recent_y = s->recent_y * 7 / 8 + abs(y) * SCROLL_ONE;

    /* Change direction only when the other one is clearly meant. */
    const int32_t along = s->sideways ? s->recent_x : s->recent_y;
    const int32_t across = s->sideways ? s->recent_y : s->recent_x;

    if (across > along + along / 2) {
        s->sideways = !s->sideways;
        s->left = s->rest = s->glide = 0;
    }
    const int32_t moved = (s->sideways ? x : y) * SCROLL_ONE;

    if ((moved > 0 && (s->left < 0 || s->glide < 0)) ||
        (moved < 0 && (s->left > 0 || s->glide > 0))) {
        s->left = s->rest = s->glide = 0; /* rolling back stops it */
    }
    s->left += moved;
    int32_t out = s->left / SCROLL_SPREAD;

    if (!out) {
        out = s->left;
    }
    s->left -= out;

    /* The ball slows down sooner than the page. Slow rolling never glides, so it stays exact. */
    if (t->glide_ms) {
        s->glide = (int32_t)((int64_t)s->glide * scroll_keep(t->glide_ms) / 65536);
        if (abs(out) >= scroll_speed(t, t->start) && abs(out) > abs(s->glide)) {
            s->glide = out;
        }
    }
    if (!t->glide_ms || abs(s->glide) < scroll_speed(t, t->end)) {
        s->glide = 0;
    }
    if (abs(s->glide) > abs(out)) {
        out = s->glide;
    }
    s->rest += out;
    const int32_t notches = s->rest / (t->step * SCROLL_ONE);

    s->rest -= notches * t->step * SCROLL_ONE;
    return notches;
}
