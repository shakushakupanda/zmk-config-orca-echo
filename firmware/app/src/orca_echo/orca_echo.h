/* SPDX-License-Identifier: 0BSD */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <zmk/behavior.h>

/* The system the keyboard is plugged into, as far as host_os.c can tell. */
enum orca_host_os {
    ORCA_HOST_UNKNOWN,
    ORCA_HOST_WINDOWS,
    ORCA_HOST_MAC, /* also iPhone and iPad */
    ORCA_HOST_LINUX, /* also Android */
    ORCA_HOST_COUNT,
};
#define ORCA_KEEP_LAYER 0xFF
#define ORCA_LAYER_BY_HOST 0xFE
#define ORCA_BLUETOOTH_SLOTS 3

/* User settings, also the byte layout used on the raw HID interface and in flash. */
struct orca_config {
    uint8_t version;
    uint8_t cpi_100;       /* 2..32, in steps of 100 CPI */
    int8_t angle;          /* -45..45 degrees, added to the sensor's mounting angle */
    uint8_t touch_speed_r; /* 0 slow .. 4 fast */
    uint8_t touch_speed_l;
    uint8_t flags;
    uint8_t scroll_layer;     /* 0 off, else the ball scrolls while this layer is active */
    uint8_t scroll_step;      /* 4..200 counts for each notch */
    uint8_t mouse_layer;      /* 0 off, else activated while the ball moves */
    uint8_t mouse_timeout_50; /* 2..100, in steps of 50 ms */
    uint8_t mouse_threshold;  /* 1..200 counts before mouse_layer activates */
    /* Added in version 2. Flavors: 0 hold-preferred, 1 balanced, 2 tap-preferred,
     * 3 tap-unless-interrupted. Times are in steps of 10 ms. */
    uint8_t mod_tap_flavor;
    uint8_t mod_tap_term;
    uint8_t layer_tap_flavor;
    uint8_t layer_tap_term;
    uint8_t quick_tap;   /* 0 off: a second press within this time repeats the tap */
    uint8_t prior_idle;  /* 0 off: always a tap this soon after another key */
    uint8_t wheel_up;    /* keycode for each notch of the left thumb wheel, 0 none */
    uint8_t wheel_down;
    /* Added in version 3 */
    uint8_t scroll_layer_2;    /* a second layer like scroll_layer */
    uint8_t mod_tap_quick_tap; /* quick_tap is for layer-taps only since then */
    /* Added in version 4: layer to start on, by enum orca_host_os; ORCA_KEEP_LAYER for none. */
    uint8_t os_layer[ORCA_HOST_COUNT];
    /* Added in version 5: the same for each Bluetooth slot and for the 2.4 GHz receiver.
     * ORCA_LAYER_BY_HOST: by os_layer. */
    uint8_t bluetooth_layer[ORCA_BLUETOOTH_SLOTS];
    uint8_t radio_layer;
};

#define ORCA_CONFIG_VERSION 5
#define ORCA_CONFIG_V1_SIZE 11
#define ORCA_CONFIG_V2_SIZE 19
#define ORCA_CONFIG_V3_SIZE 21
#define ORCA_CONFIG_V4_SIZE 25
#define ORCA_KEYS 56 /* 4 rows of 14, both halves */
#define ORCA_FLAG_REVERSE_R 0x01
#define ORCA_FLAG_REVERSE_L 0x02
#define ORCA_FLAG_TAP_R 0x04
#define ORCA_FLAG_TAP_L 0x08
#define ORCA_FLAG_REVERSE_BALL 0x10
#define ORCA_FLAG_NO_CHARGE_LED 0x20
#define ORCA_FLAG_ALL 0x3F

extern struct orca_config orca_config;

/* More settings, as there is no room left in the reply that carries the ones above. */
#define ORCA_MOTION_VERSION 2
#define ORCA_MOTION_V1_SIZE 6
struct orca_motion {
    uint8_t version;
    uint8_t precise_speed;   /* 5..100 % of the usual speed */
    uint8_t precise_layer;   /* 0 = none */
    uint8_t precise_layer_2;
    uint8_t scroll_smooth;   /* ORCA_SCROLL_ bits */
    /* Version 1 had a choice of three lengths in place of these. */
    uint8_t glide_time_10;   /* x 10 ms until 37 % of the speed is left; 0 = no glide */
    uint8_t glide_start;     /* notches a second from which a roll glides on */
    uint8_t glide_end;       /* notches a second at which it stops */
} __packed;

#define ORCA_SCROLL_SMOOTH 0x01    /* the ball */
#define ORCA_SCROLL_PADS_STOP 0x02 /* no glide after a swipe on a pad */
#define ORCA_SCROLL_ALL 0x03

extern struct orca_motion orca_motion;
void orca_motion_load(void);
bool orca_motion_command(uint8_t *data, uint8_t length);

/* How much of the ball's motion reaches the cursor. */
int32_t orca_pointer_percent(void);

/* Scroll by motion of the ball; and end what is left of it. */
void orca_ball_scroll(int32_t x, int32_t y);
bool orca_ball_scroll_stop(void); /* true if there was something left */

/* A swipe on a touch pad: its notches, and the finger leaving. Stop ends the glide of both. */
void orca_pad_moved(int32_t notches, bool left);
void orca_pad_let_go(bool left);
bool orca_pad_stop(void);

/* Raw HID commands D4 (read), D5 (write) and D6 (defaults) for the settings, D7 for pressed
 * keys and active layers, D8 (read) and D9 (write) for the hold-tap flavor of single keys. */
void orca_config_command(uint8_t *data);

/* Called after orca_config changed. */
void orca_trackball_config_changed(void);
void orca_link_config_changed(void);
void orca_host_os_config_changed(void);

/* False until the settings in flash were read. */
bool orca_config_ready(void);

/* Load the keys changed on the settings page. The settings system must be ready. */
void orca_keymap_load(void);

/* Handle a 32-byte request in place; false if the command is not known or not valid. */
bool orca_keymap_command(uint8_t *data, uint8_t length);
bool orca_device_command(uint8_t *data, uint8_t length);

bool orca_combo_command(uint8_t *data, uint8_t length);
bool orca_macro_command(uint8_t *data, uint8_t length);
bool orca_os_keys_command(uint8_t *data, uint8_t length);

/* Whether the keys for a Mac, iPhone or iPad are the right ones now. */
bool orca_host_is_apple(void);

#define ORCA_COMBOS 24
#define ORCA_MACROS 16
#define ORCA_OS_KEYS 64

/* Combos: those of the keymap file at first, then those kept in flash. */
void orca_combo_init(void);
void orca_combo_load(void);
void orca_macro_load(void);
void orca_os_keys_load(void);

/* Which system was last seen in each Bluetooth slot. */
void orca_host_os_load(void);

/* Queue pointer motion. */
void orca_pointer_move(int32_t x, int32_t y);

/* Queue wheel notches; sent together with any pending pointer motion. */
void orca_pointer_add_wheel(int32_t notches);
void orca_pointer_add_pan(int32_t notches);

/* Turn the left thumb wheel by a number of notches. */
void orca_wheel_turn(int32_t notches);

/* Scroll by touch pad notches, in the sensor's own direction. */
void orca_touch_scroll(int32_t notches, bool left);

/* Fill bytes 1.. of a 32-byte raw HID reply with touch pad diagnostics. */
void orca_touch_diag(uint8_t *data);

/* The same for the link to U2 and the left half. */
void orca_link_diag(uint8_t *data);
void orca_link_sensor_diag(uint8_t *data);

/* The same for the connected system: command DA. */
void orca_host_os_diag(uint8_t *data);

/* The same for the Bluetooth connection: command E2. */
void orca_wireless_diag(uint8_t *data);

/* The same for pairing with the 2.4 GHz receiver: command E3. */
void orca_radio_pair_diag(uint8_t *data);

/* 12 bytes: mouse reports that left and how long the last one waited, then the longest wait, the
 * longest gap between two looks at the sensor and the largest step, each since last asked. */
void orca_wireless_delay(uint8_t *data);

/* In src/combo.c: forget all combos, and add one to a slot below ORCA_COMBOS. */
void orca_combo_clear(void);
int orca_combo_add(uint8_t slot, const uint8_t *keys, uint8_t key_count,
                   const struct zmk_behavior_binding *binding, uint32_t layers, int32_t timeout_ms,
                   int32_t prior_idle_ms, bool slow_release);
