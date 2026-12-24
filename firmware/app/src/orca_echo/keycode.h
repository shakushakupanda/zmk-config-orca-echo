/* SPDX-License-Identifier: 0BSD */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <zmk/behavior.h>

/*
 * The 16-bit numbers the settings page uses for what a key does:
 *
 *   0000        nothing              0001        same as the layer below
 *   0004-00FF   one key, media key or mouse action
 *   0100-1FFF   the same with modifiers in bits 8-12
 *   2000-3FFF   key when tapped, modifiers (bits 8-12) when held
 *   4000-4FFF   key when tapped, layer (bits 8-11) when held
 *   5200-527F   go to, hold or toggle a layer (bits 0-4)
 *   5280-529F   layer for the next key only
 *   52A0-52BF   modifiers for the next key only
 *   7700-770F   play a macro (macros.c)
 *   7D00-7D3F   one key for Windows and another for a Mac (os_keys.c)
 *   7D40        precise mode while held (motion.c)
 *   7E00-7E02   Bluetooth slot: use when tapped, pair when held for 3 seconds
 *   7E04        2.4 GHz receiver: the same
 *   7F00-7F1F   a binding of the keymap file that has no number of its own
 *
 * Modifiers: bits 0-3 are Ctrl, Shift, Alt and GUI, bit 4 picks the right-hand ones.
 */
#define ORCA_CODE_NONE 0x0000
#define ORCA_CODE_THROUGH 0x0001
#define ORCA_CODE_VOLUME_UP 0x00A9
#define ORCA_CODE_VOLUME_DOWN 0x00AA
#define ORCA_CODE_POINTER_UP 0x00CD
#define ORCA_CODE_POINTER_DOWN 0x00CE
#define ORCA_CODE_POINTER_LEFT 0x00CF
#define ORCA_CODE_POINTER_RIGHT 0x00D0
#define ORCA_CODE_BUTTON_1 0x00D1
#define ORCA_CODE_BUTTON_8 0x00D8
#define ORCA_CODE_WHEEL_UP 0x00D9
#define ORCA_CODE_WHEEL_DOWN 0x00DA
#define ORCA_CODE_WHEEL_LEFT 0x00DB
#define ORCA_CODE_WHEEL_RIGHT 0x00DC
#define ORCA_CODE_SINGLE_END 0x2000 /* below: one key or mouse action, with modifiers */
#define ORCA_CODE_MACRO 0x7700
#define ORCA_CODE_OS_KEY 0x7D00
#define ORCA_OS_KEY_BEHAVIOR "orca_os_key"
#define ORCA_CODE_PRECISE 0x7D40
#define ORCA_PRECISE_BEHAVIOR "orca_precise"
#define ORCA_CODE_BLUETOOTH 0x7E00
#define ORCA_CODE_RADIO 0x7E04
#define ORCA_CODE_FILE_ONLY 0x7F00
#define ORCA_FILE_ONLY_MAX 32

/* False, with the binding untouched, if the number means nothing to this keyboard. */
bool orca_code_to_binding(uint16_t code, struct zmk_behavior_binding *binding);

/* The number for a binding, or -1 if it has none. */
int orca_binding_to_code(const struct zmk_behavior_binding *binding);

/* In keymap_store.c: the same for any binding of the keymap file, by numbers from 7F00 up for
 * those without one of their own, and back. */
uint16_t orca_number_file_binding(const struct zmk_behavior_binding *binding);
bool orca_resolve_code(uint16_t code, struct zmk_behavior_binding *binding);
