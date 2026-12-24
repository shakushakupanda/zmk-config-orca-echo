/*
 * SPDX-License-Identifier: 0BSD
 *
 * The Orca echo test build drives no LEDs and has no encoder on the right half.
 * These satisfy callers in the shared Keychron code.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <zmk/leds.h>

struct zmk_behavior_binding;

void blue_led_set_state(uint8_t led_state, uint8_t index) {}
void led_24G_set_state(uint8_t led_state) {}
void led_bat_display(void) {}
void led_bat_low(void) {}
void led_charge_set_state(uint8_t state) {}
void led_recover(uint8_t stop_rgb) {}
void leds_pwroff(void) {}

/* Only reached from encoder events, which cannot occur without sensors. */
struct zmk_behavior_binding *get_zmk_encode_map(uint8_t layer) { return NULL; }

/* The lock-key state is only remembered; there is no indicator to show it on. */
static hid_led_t lock_state;
void keyboad_led_set_onoff(uint8_t led_state) { lock_state.raw = led_state; }
hid_led_t keyboard_get_led_state(void) { return lock_state; }

/* Flags that survive a reset. Only the RGB and display code reads them, and neither is built. */
void aon_write_state(uint8_t state) {}
void aon_clear_state(uint8_t state) {}
