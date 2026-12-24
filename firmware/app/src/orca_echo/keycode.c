/*
 * SPDX-License-Identifier: 0BSD
 *
 * Translates between the numbers of the settings page (see keycode.h) and ZMK bindings.
 */
#include <string.h>
#include <zephyr/sys/util.h>

#include <zmk/keymap.h>

#include "keycode.h"
#include "orca_echo.h"

#define PAGE_SYSTEM 0x01
#define PAGE_KEYBOARD 0x07
#define PAGE_CONSUMER 0x0C
#define USAGE(page, id) (((uint32_t)(page) << 16) | (id))

#define FIRST_KEY 0x04
#define LAST_KEY 0xA4
#define FIRST_MODIFIER 0xE0
#define LAST_MODIFIER 0xE7

/* Numbers A5 and up, in order. */
#define FIRST_SPECIAL 0xA5
static const uint32_t special_usages[] = {
    USAGE(PAGE_SYSTEM, 0x81),    /* A5 power off */
    USAGE(PAGE_SYSTEM, 0x82),    /* A6 sleep */
    USAGE(PAGE_SYSTEM, 0x83),    /* A7 wake up */
    USAGE(PAGE_CONSUMER, 0xE2),  /* A8 mute */
    USAGE(PAGE_CONSUMER, 0xE9),  /* A9 volume up */
    USAGE(PAGE_CONSUMER, 0xEA),  /* AA volume down */
    USAGE(PAGE_CONSUMER, 0xB5),  /* AB next track */
    USAGE(PAGE_CONSUMER, 0xB6),  /* AC previous track */
    USAGE(PAGE_CONSUMER, 0xB7),  /* AD stop */
    USAGE(PAGE_CONSUMER, 0xCD),  /* AE play or pause */
    USAGE(PAGE_CONSUMER, 0x183), /* AF media player */
    USAGE(PAGE_CONSUMER, 0xCC),  /* B0 stop and eject */
    USAGE(PAGE_CONSUMER, 0x18A), /* B1 mail */
    USAGE(PAGE_CONSUMER, 0x192), /* B2 calculator */
    USAGE(PAGE_CONSUMER, 0x194), /* B3 file browser */
    USAGE(PAGE_CONSUMER, 0x221), /* B4 search */
    USAGE(PAGE_CONSUMER, 0x223), /* B5 home page */
    USAGE(PAGE_CONSUMER, 0x224), /* B6 back */
    USAGE(PAGE_CONSUMER, 0x225), /* B7 forward */
    USAGE(PAGE_CONSUMER, 0x226), /* B8 stop loading */
    USAGE(PAGE_CONSUMER, 0x227), /* B9 reload */
    USAGE(PAGE_CONSUMER, 0x22A), /* BA bookmarks */
    USAGE(PAGE_CONSUMER, 0xB3),  /* BB fast forward */
    USAGE(PAGE_CONSUMER, 0xB4),  /* BC rewind */
    USAGE(PAGE_CONSUMER, 0x6F),  /* BD brighter */
    USAGE(PAGE_CONSUMER, 0x70),  /* BE darker */
    USAGE(PAGE_CONSUMER, 0x19F), /* BF control panel */
    USAGE(PAGE_CONSUMER, 0x1CB), /* C0 assistant */
    USAGE(PAGE_CONSUMER, 0x29F), /* C1 show all windows */
    USAGE(PAGE_CONSUMER, 0x2A0), /* C2 app launcher */
};

enum layer_action { LAYER_GO, LAYER_HOLD, LAYER_TOGGLE, LAYER_NEXT_KEY };
static const struct {
    uint16_t base;
    char *behavior;
} layer_actions[] = {
    [LAYER_GO] = {0x5200, "to_layer"},
    [LAYER_HOLD] = {0x5220, "momentary_layer"},
    [LAYER_TOGGLE] = {0x5260, "toggle_layer"},
    [LAYER_NEXT_KEY] = {0x5280, "sticky_layer"},
};
static const struct {
    uint16_t code;
    char *behavior;
} plain_actions[] = {
    {ORCA_CODE_BLUETOOTH, "bt_pair_0"},
    {ORCA_CODE_BLUETOOTH + 1, "bt_pair_1"},
    {ORCA_CODE_BLUETOOTH + 2, "bt_pair_2"},
    {ORCA_CODE_RADIO, "ppt_pair_0"},
    {ORCA_CODE_PRECISE, ORCA_PRECISE_BEHAVIOR},
};
#define NEXT_KEY_MODS 0x52A0
#define FIELD_5_BITS 0x1F

#define HOLD_MODS ORCA_CODE_SINGLE_END
#define HOLD_LAYER 0x4000
#define HOLD_LAYER_END 0x5000

static bool is_mouse(uint8_t key) {
    return IN_RANGE(key, ORCA_CODE_POINTER_UP, ORCA_CODE_WHEEL_RIGHT);
}

/* ---- Single keys: 0 when there is no match ---- */

static uint32_t key_to_usage(uint8_t key) {
    if (IN_RANGE(key, FIRST_KEY, LAST_KEY) || IN_RANGE(key, FIRST_MODIFIER, LAST_MODIFIER)) {
        return USAGE(PAGE_KEYBOARD, key);
    }
    if (IN_RANGE(key, FIRST_SPECIAL, FIRST_SPECIAL + ARRAY_SIZE(special_usages) - 1)) {
        return special_usages[key - FIRST_SPECIAL];
    }
    return 0;
}

static uint8_t usage_to_key(uint32_t usage) {
    const uint32_t id = usage & 0xFFFF;
    const uint32_t page = usage >> 16;

    /* ZMK takes a usage without a page as a keyboard key. */
    if (page == PAGE_KEYBOARD || page == 0) {
        const bool known =
            IN_RANGE(id, FIRST_KEY, LAST_KEY) || IN_RANGE(id, FIRST_MODIFIER, LAST_MODIFIER);
        return known ? id : 0;
    }
    for (int i = 0; i < ARRAY_SIZE(special_usages); i++) {
        if (special_usages[i] == usage) {
            return FIRST_SPECIAL + i;
        }
    }
    return 0;
}

/* ---- Modifiers: one bit each in ZMK, four bits and a side here ---- */

static uint8_t mods_to_zmk(uint8_t mods) {
    return mods & BIT(4) ? (mods & 0x0F) << 4 : mods & 0x0F;
}

/* -1 if both sides are used at once, which the short form cannot express. */
static int mods_from_zmk(uint8_t flags) {
    if (!(flags >> 4)) {
        return flags;
    }
    return flags & 0x0F ? -1 : BIT(4) | (flags >> 4);
}

/* A usage that presses all of the given modifiers: the first is the key, the rest go along. */
static uint32_t mods_to_usage(uint8_t mods) {
    const uint8_t flags = mods_to_zmk(mods);

    if (!flags) {
        return 0;
    }
    const int key = __builtin_ctz(flags);

    return ((uint32_t)(flags & ~BIT(key)) << 24) | USAGE(PAGE_KEYBOARD, FIRST_MODIFIER + key);
}

static int usage_to_mods(uint32_t usage) {
    const uint8_t key = usage_to_key(usage & 0xFFFFFF);

    if (!IN_RANGE(key, FIRST_MODIFIER, LAST_MODIFIER)) {
        return -1;
    }
    return mods_from_zmk((usage >> 24) | BIT(key - FIRST_MODIFIER));
}

/* ---- Tap side of a key with two functions ---- */

static bool set_tap(struct zmk_behavior_binding *b, uint8_t key, char *for_keys, char *for_mouse) {
    b->behavior_dev = is_mouse(key) ? for_mouse : for_keys;
    b->param2 = is_mouse(key) ? key : key_to_usage(key);
    return b->param2 != 0;
}

static uint8_t get_tap(const struct zmk_behavior_binding *b, const char *for_mouse) {
    if (!strcmp(b->behavior_dev, for_mouse)) {
        return is_mouse(b->param2) ? b->param2 : 0;
    }
    return usage_to_key(b->param2); /* a tap with modifiers has no number */
}

/* ---- Whole bindings ---- */

static bool convert(uint16_t code, struct zmk_behavior_binding *b) {
    const uint8_t key = code & 0xFF;
    const uint8_t mods = (code >> 8) & FIELD_5_BITS;
    const uint8_t low = code & FIELD_5_BITS;

    if (code == ORCA_CODE_NONE || code == ORCA_CODE_THROUGH) {
        b->behavior_dev = code == ORCA_CODE_NONE ? "none" : "transparent";
        return true;
    }
    if (code < HOLD_MODS) {
        if (is_mouse(key)) {
            b->behavior_dev = "mouse_key_press";
            b->param1 = key;
            return !mods;
        }
        b->behavior_dev = "key_press";
        b->param1 = key_to_usage(key);
        if (!b->param1) {
            return false;
        }
        b->param1 |= (uint32_t)mods_to_zmk(mods) << 24;
        return true;
    }
    if (code < HOLD_LAYER) {
        b->param1 = mods_to_usage(mods);
        return b->param1 && set_tap(b, key, "mod_tap", "mod_tap_mouse");
    }
    if (code < HOLD_LAYER_END) {
        b->param1 = (code >> 8) & 0x0F;
        return b->param1 < ZMK_KEYMAP_LAYERS_LEN &&
               set_tap(b, key, "layer_tap", "layer_tap_mouse");
    }
    for (int i = 0; i < ARRAY_SIZE(layer_actions); i++) {
        if ((code & ~FIELD_5_BITS) == layer_actions[i].base) {
            b->behavior_dev = layer_actions[i].behavior;
            b->param1 = low;
            return low < ZMK_KEYMAP_LAYERS_LEN;
        }
    }
    if ((code & ~FIELD_5_BITS) == NEXT_KEY_MODS) {
        b->behavior_dev = "sticky_key";
        b->param1 = mods_to_usage(low);
        return b->param1 != 0;
    }
    for (int i = 0; i < ARRAY_SIZE(plain_actions); i++) {
        if (code == plain_actions[i].code) {
            b->behavior_dev = plain_actions[i].behavior;
            return true;
        }
    }
    if (IN_RANGE(code, ORCA_CODE_MACRO, ORCA_CODE_MACRO + ORCA_MACROS - 1)) {
        b->behavior_dev = "zm_ma";
        b->param1 = code - ORCA_CODE_MACRO;
        return true;
    }
    if (IN_RANGE(code, ORCA_CODE_OS_KEY, ORCA_CODE_OS_KEY + ORCA_OS_KEYS - 1)) {
        b->behavior_dev = ORCA_OS_KEY_BEHAVIOR;
        b->param1 = code - ORCA_CODE_OS_KEY;
        return true;
    }
    return false;
}

bool orca_code_to_binding(uint16_t code, struct zmk_behavior_binding *binding) {
    struct zmk_behavior_binding made = {0};

    if (!convert(code, &made)) {
        return false;
    }
    *binding = made;
    return true;
}

int orca_binding_to_code(const struct zmk_behavior_binding *b) {
    const char *name = b->behavior_dev;

    if (!name || !strcmp(name, "none")) {
        return ORCA_CODE_NONE;
    }
    if (!strcmp(name, "transparent")) {
        return ORCA_CODE_THROUGH;
    }
    if (!strcmp(name, "mouse_key_press")) {
        return is_mouse(b->param1) ? (int)b->param1 : -1;
    }
    if (!strcmp(name, "key_press")) {
        const uint8_t key = usage_to_key(b->param1 & 0xFFFFFF);
        const int mods = mods_from_zmk(b->param1 >> 24);

        return key && mods >= 0 ? (mods << 8) | key : -1;
    }
    if (!strcmp(name, "mod_tap") || !strcmp(name, "mod_tap_mouse")) {
        const int mods = usage_to_mods(b->param1);
        const uint8_t key = get_tap(b, "mod_tap_mouse");

        return key && mods >= 0 ? HOLD_MODS | (mods << 8) | key : -1;
    }
    if (!strcmp(name, "layer_tap") || !strcmp(name, "layer_tap_mouse")) {
        const uint8_t key = get_tap(b, "layer_tap_mouse");

        return key && b->param1 <= 0x0F ? HOLD_LAYER | (b->param1 << 8) | key : -1;
    }
    for (int i = 0; i < ARRAY_SIZE(layer_actions); i++) {
        if (!strcmp(name, layer_actions[i].behavior)) {
            return b->param1 <= FIELD_5_BITS ? layer_actions[i].base | b->param1 : -1;
        }
    }
    if (!strcmp(name, "sticky_key")) {
        const int mods = usage_to_mods(b->param1);

        return mods >= 0 ? NEXT_KEY_MODS | mods : -1;
    }
    for (int i = 0; i < ARRAY_SIZE(plain_actions); i++) {
        if (!strcmp(name, plain_actions[i].behavior)) {
            return plain_actions[i].code;
        }
    }
    if (!strcmp(name, "zm_ma")) {
        return b->param1 < ORCA_MACROS ? ORCA_CODE_MACRO + (int)b->param1 : -1;
    }
    if (!strcmp(name, ORCA_OS_KEY_BEHAVIOR)) {
        return b->param1 < ORCA_OS_KEYS ? ORCA_CODE_OS_KEY + (int)b->param1 : -1;
    }
    return -1;
}
