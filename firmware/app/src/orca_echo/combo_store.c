/*
 * SPDX-License-Identifier: 0BSD
 *
 * Combos that can be changed on the settings page. src/combo.c recognizes them.
 */
#include <string.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>

#include <zmk/keymap.h>

#include "keycode.h"
#include "orca_echo.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define COMBOS ORCA_COMBOS
#define KEYS_MAX 4
#define NO_KEY 0xFF
#define ALL_LAYERS BIT_MASK(ZMK_KEYMAP_LAYERS_LEN)
#define SAVE_DELAY_MS 1500

BUILD_ASSERT(CONFIG_ZMK_COMBO_MAX_KEYS_PER_COMBO == KEYS_MAX);
BUILD_ASSERT(ZMK_KEYMAP_LAYERS_LEN <= 16);

/* Also the layout on the raw HID interface and in flash (little-endian). */
struct combo {
    uint8_t key[KEYS_MAX]; /* positions, unused ones last and NO_KEY; all NO_KEY: empty */
    uint16_t code;         /* see keycode.h */
    uint16_t layers;       /* one bit each */
    uint8_t timeout_5;     /* all keys within this time, in steps of 5 ms */
    uint8_t prior_idle_10; /* no other key this long before, in steps of 10 ms, 0 off */
    uint8_t flags;
} __packed;
#define FLAG_SLOW_RELEASE BIT(0) /* held until the last key is up */

static const struct combo empty = {.key = {NO_KEY, NO_KEY, NO_KEY, NO_KEY}};

static struct combo from_file[COMBOS];
static struct combo_record {
    uint16_t revision;
    struct combo combo[COMBOS];
} __packed in_use;

/* ---- Combos of the keymap file ---- */

struct file_combo {
    uint8_t key[KEYS_MAX];
    uint8_t keys;
    int8_t layer[ZMK_KEYMAP_LAYERS_LEN];
    uint8_t layer_count;
    int32_t timeout_ms;
    int32_t prior_idle_ms;
    bool slow_release;
    struct zmk_behavior_binding binding;
};

#define FILE_COMBO(node)                                                                           \
    {                                                                                              \
        .key = DT_PROP(node, key_positions),                                                       \
        .keys = DT_PROP_LEN(node, key_positions),                                                  \
        .layer = DT_PROP(node, layers),                                                            \
        .layer_count = DT_PROP_LEN(node, layers),                                                  \
        .timeout_ms = DT_PROP(node, timeout_ms),                                                   \
        .prior_idle_ms = DT_PROP(node, require_prior_idle_ms),                                     \
        .slow_release = DT_PROP(node, slow_release),                                               \
        .binding = ZMK_KEYMAP_EXTRACT_BINDING(0, node),                                            \
    },

static const struct file_combo file_combos[] = {
#if DT_HAS_COMPAT_STATUS_OKAY(zmk_combos)
    DT_FOREACH_CHILD(DT_INST(0, zmk_combos), FILE_COMBO)
#endif
};
BUILD_ASSERT(ARRAY_SIZE(file_combos) <= COMBOS, "Too many combos in the keymap file");

static struct combo convert_file_combo(const struct file_combo *file) {
    struct combo made = empty;

    memcpy(made.key, file->key, file->keys);
    for (int i = 0; i < file->layer_count; i++) {
        /* -1 stands for every layer. */
        made.layers |= file->layer[i] < 0 ? ALL_LAYERS : BIT(file->layer[i]);
    }
    made.timeout_5 = CLAMP(file->timeout_ms / 5, 1, UINT8_MAX);
    made.prior_idle_10 = CLAMP(file->prior_idle_ms / 10, 0, UINT8_MAX);
    made.flags = file->slow_release ? FLAG_SLOW_RELEASE : 0;
    made.code = orca_number_file_binding(&file->binding);
    return made;
}

/* ---- Handing them to src/combo.c ---- */

static int key_count(const struct combo *combo) {
    int count = 0;

    while (count < KEYS_MAX && combo->key[count] != NO_KEY) {
        count++;
    }
    return count;
}

static bool valid(const struct combo *combo) {
    struct zmk_behavior_binding binding;
    const int count = key_count(combo);

    if (!count) {
        return true;
    }
    for (int i = 0; i < KEYS_MAX; i++) {
        if (i >= count ? combo->key[i] != NO_KEY : combo->key[i] >= ORCA_KEYS) {
            return false;
        }
        for (int j = 0; j < i && i < count; j++) {
            if (combo->key[i] == combo->key[j]) {
                return false;
            }
        }
    }
    return count >= 2 && combo->layers && !(combo->layers & ~ALL_LAYERS) && combo->timeout_5 &&
           !(combo->flags & ~FLAG_SLOW_RELEASE) && combo->code != ORCA_CODE_THROUGH &&
           orca_resolve_code(combo->code, &binding);
}

/* src/combo.c has room for a limited number of combos on one key. */
static bool fits(void) {
    uint8_t used[ORCA_KEYS] = {0};

    for (int i = 0; i < COMBOS; i++) {
        for (int k = 0; k < key_count(&in_use.combo[i]); k++) {
            if (++used[in_use.combo[i].key[k]] > CONFIG_ZMK_COMBO_MAX_COMBOS_PER_KEY) {
                return false;
            }
        }
    }
    return true;
}

static void activate_all(void) {
    orca_combo_clear();
    for (int i = 0; i < COMBOS; i++) {
        const struct combo *combo = &in_use.combo[i];
        const int count = key_count(combo);
        struct zmk_behavior_binding binding;

        if (count && orca_resolve_code(combo->code, &binding)) {
            orca_combo_add(i, combo->key, count, &binding, combo->layers, combo->timeout_5 * 5,
                           combo->prior_idle_10 * 10, combo->flags & FLAG_SLOW_RELEASE);
        }
    }
}

/* ---- Flash: one record, used only with the keymap file it was made for ---- */

static bool loaded_record;

static void save_handler(struct k_work *work) {
    const int err = memcmp(in_use.combo, from_file, sizeof(from_file))
                        ? settings_save_one("orcacombo/all", &in_use, sizeof(in_use))
                        : settings_delete("orcacombo/all");

    if (err) {
        LOG_ERR("Combos not saved (%d)", err);
    }
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_handler);

static int load_record(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    static struct combo_record stored;

    if (len != sizeof(stored) || read_cb(cb_arg, &stored, sizeof(stored)) != sizeof(stored) ||
        stored.revision != ORCA_ECHO_KEYMAP_REV) {
        return 0;
    }
    for (int i = 0; i < COMBOS; i++) {
        in_use.combo[i] = valid(&stored.combo[i]) ? stored.combo[i] : empty;
    }
    loaded_record = true;
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcacombo, "orcacombo", NULL, load_record, NULL, NULL);

void orca_combo_init(void) {
    in_use.revision = ORCA_ECHO_KEYMAP_REV;
    for (int i = 0; i < COMBOS; i++) {
        struct combo combo = empty;

        if (i < ARRAY_SIZE(file_combos)) {
            combo = convert_file_combo(&file_combos[i]);
            if (!valid(&combo)) {
                LOG_WRN("Combo %d of the keymap file cannot be used", i);
                combo = empty;
            }
        }
        from_file[i] = in_use.combo[i] = combo;
    }
    activate_all();
}

void orca_combo_load(void) {
    settings_load_subtree("orcacombo");
    if (loaded_record) {
        activate_all();
    }
}

/* ---- Requests from the settings page. The reply replaces the request. ----
 *
 * DB n          read a combo: reply DB, n, number of combos, 0, struct combo
 * DC n 0 0 ...  write a combo (from byte 4); n = FF brings back those of the keymap file
 */
#define COMMAND_READ 0xDB
#define COMMAND_WRITE 0xDC
#define RESTORE 0xFF
#define RECORD_AT 4
BUILD_ASSERT(RECORD_AT + sizeof(struct combo) <= 32);

bool orca_combo_command(uint8_t *data, uint8_t length) {
    if (data[0] != COMMAND_READ && data[0] != COMMAND_WRITE) {
        return false;
    }
    const uint8_t index = data[1];
    const bool restore = data[0] == COMMAND_WRITE && index == RESTORE;

    if (index >= COMBOS && !restore) {
        return false;
    }
    if (data[0] == COMMAND_WRITE) {
        if (restore) {
            memcpy(in_use.combo, from_file, sizeof(from_file));
        } else {
            const struct combo before = in_use.combo[index];
            struct combo fresh;

            memcpy(&fresh, &data[RECORD_AT], sizeof(fresh));
            if (!valid(&fresh)) {
                return false;
            }
            in_use.combo[index] = key_count(&fresh) ? fresh : empty;
            if (!fits()) {
                in_use.combo[index] = before;
                return false;
            }
        }
        activate_all();
        k_work_reschedule(&save_work, K_MSEC(SAVE_DELAY_MS));
    }
    memset(&data[2], 0, length - 2);
    data[2] = COMBOS;
    if (!restore) {
        memcpy(&data[RECORD_AT], &in_use.combo[index], sizeof(struct combo));
    }
    return true;
}
