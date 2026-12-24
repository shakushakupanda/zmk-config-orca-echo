/* SPDX-License-Identifier: 0BSD */
#pragma once

/* The arithmetic of scroll.c, apart from the firmware so that it can be tested on a computer. */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define SCROLL_ONE 256      /* fractions of a sensor count */
#define SCROLL_SPREAD 4     /* a quarter of what is left goes out at each tick */
#define SCROLL_GLIDE_MAX 3

struct scroll_state {
    int32_t left;   /* moved but not sent */
    int32_t rest;   /* sent out, less than a notch */
    int32_t glide;  /* counts for each tick, signed; 0 when not gliding */
    int32_t recent_x, recent_y; /* fading averages, to tell the direction */
    bool sideways;
};

static inline bool scroll_busy(const struct scroll_state *s) {
    return s->left || s->glide || s->recent_x || s->recent_y;
}

/* Returns the notches to send now. step: counts for a notch. glide: 0 none to 3 long. */
static inline int32_t scroll_tick(struct scroll_state *s, int32_t x, int32_t y, int32_t step,
                                  int glide) {
    /* What stays of the speed after a tick of 8 ms, of 1024: for about 0.15, 0.3 and 0.6 s. */
    static const int32_t keep[SCROLL_GLIDE_MAX + 1] = {0, 971, 997, 1010};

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
    const int32_t fast = step * SCROLL_ONE / 3;
    const int32_t slowest = step * SCROLL_ONE / 25;

    s->glide = s->glide / 1024 * keep[glide] + s->glide % 1024 * keep[glide] / 1024;
    if (glide && abs(out) > fast && abs(out) > abs(s->glide)) {
        s->glide = out;
    }
    if (abs(s->glide) < slowest) {
        s->glide = 0;
    }
    if (abs(s->glide) > abs(out)) {
        out = s->glide;
    }
    s->rest += out;
    const int32_t notches = s->rest / (step * SCROLL_ONE);

    s->rest -= notches * step * SCROLL_ONE;
    return notches;
}
