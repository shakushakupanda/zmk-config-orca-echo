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

/*
 * src/launcher is not built (see settings_usb.c, keymap_store.c, keycode.c and mouse_keys.c).
 * What follows is left for shared code that still asks for it.
 */
uint8_t macro_exec_start;
uint8_t macro_exec_end;
void dynamic_keymap_macro_send(uint8_t id) {}

/* Settings over the 2.4 GHz link, which this USB-only build does not use. */
void launcher_set_path(int path) {}
void raw_hid_receive(uint8_t *data, uint8_t length) {}
uint8_t get_report_rate(void) { return 1; }
void set_ppt_report_rate(void) {}
void set_usb_report_rate(void) {}

/* The report format is chosen automatically, and the Mac/Win switch is not wired up. */
void launcher_update_nkro(uint8_t nkro) {}
bool dip_switch_update_user(uint8_t index, bool active) { return true; }
