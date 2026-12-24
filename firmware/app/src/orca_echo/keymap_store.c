/*
 * SPDX-License-Identifier: 0BSD
 *
 * The keymap as the settings page sees it: one number per key and layer (see keycode.h).
 * What differs from the keymap file is kept in flash, one record per layer.
 */
#include <stdlib.h>
#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <zmk/keymap.h>

#include "keycode.h"
#include "orca_echo.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LAYERS ZMK_KEYMAP_LAYERS_LEN
#define SAVE_DELAY_MS 1500
#define COLUMNS 14 /* of the grid the settings page addresses keys by */

/* ORCA_ECHO_KEYMAP_REV changes with the keymap file (see CMakeLists.txt). Records made for
 * another file are ignored, so a build with a new keymap starts from that keymap. */
struct layer_record {
    uint16_t revision;
    uint16_t code[ORCA_KEYS];
} __packed;

/* From src/keymap.c. */
struct zmk_behavior_binding *get_zmk_keymap(uint8_t layer, uint8_t pos);

static uint16_t from_file[LAYERS][ORCA_KEYS];
static uint16_t in_use[LAYERS][ORCA_KEYS];

static struct zmk_behavior_binding file_only[ORCA_FILE_ONLY_MAX];
static uint8_t file_only_count;

static uint32_t unsaved_layers;
BUILD_ASSERT(LAYERS <= 32);

uint16_t orca_number_file_binding(const struct zmk_behavior_binding *binding) {
    const int code = orca_binding_to_code(binding);

    if (code >= 0) {
        return code;
    }
    if (file_only_count == ORCA_FILE_ONLY_MAX) {
        LOG_WRN("Too many bindings without a number; %s is shown as empty", binding->behavior_dev);
        return ORCA_CODE_NONE;
    }
    file_only[file_only_count] = *binding;
    return ORCA_CODE_FILE_ONLY + file_only_count++;
}

static int read_keymap_file(void) {
    for (int layer = 0; layer < LAYERS; layer++) {
        for (int key = 0; key < ORCA_KEYS; key++) {
            from_file[layer][key] = orca_number_file_binding(get_zmk_keymap(layer, key));
        }
    }
    memcpy(in_use, from_file, sizeof(in_use));
    orca_combo_init();
    return 0;
}
SYS_INIT(read_keymap_file, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

bool orca_resolve_code(uint16_t code, struct zmk_behavior_binding *binding) {
    if (!IN_RANGE(code, ORCA_CODE_FILE_ONLY, ORCA_CODE_FILE_ONLY + ORCA_FILE_ONLY_MAX - 1)) {
        return orca_code_to_binding(code, binding);
    }
    if (code - ORCA_CODE_FILE_ONLY >= file_only_count) {
        return false;
    }
    *binding = file_only[code - ORCA_CODE_FILE_ONLY];
    return true;
}

static bool assign(uint8_t layer, uint8_t key, uint16_t code) {
    struct zmk_behavior_binding binding;

    if (code == in_use[layer][key]) {
        return true;
    }
    if (!orca_resolve_code(code, &binding)) {
        return false;
    }
    *get_zmk_keymap(layer, key) = binding;
    in_use[layer][key] = code;
    return true;
}

/* ---- Flash ---- */

static void record_name(char *name, size_t size, int layer) {
    snprintk(name, size, "orcakeys/%d", layer);
}

static void save_handler(struct k_work *work) {
    char name[16];

    for (int layer = 0; layer < LAYERS; layer++) {
        if (!(unsaved_layers & BIT(layer))) {
            continue;
        }
        record_name(name, sizeof(name), layer);

        int err;
        if (memcmp(in_use[layer], from_file[layer], sizeof(in_use[layer]))) {
            struct layer_record record = {.revision = ORCA_ECHO_KEYMAP_REV};

            memcpy(record.code, in_use[layer], sizeof(record.code));
            err = settings_save_one(name, &record, sizeof(record));
        } else {
            err = settings_delete(name);
        }
        if (err) {
            LOG_ERR("Layer %d not saved (%d)", layer, err);
        } else {
            unsaved_layers &= ~BIT(layer);
        }
    }
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_handler);

static void save_later(uint32_t layers) {
    unsaved_layers |= layers;
    k_work_reschedule(&save_work, K_MSEC(SAVE_DELAY_MS));
}

static int load_record(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    struct layer_record record;
    char *end;
    const unsigned long layer = strtoul(name, &end, 10);

    if (end == name || layer >= LAYERS || len != sizeof(record) ||
        read_cb(cb_arg, &record, sizeof(record)) != sizeof(record) ||
        record.revision != ORCA_ECHO_KEYMAP_REV) {
        return 0;
    }
    for (int key = 0; key < ORCA_KEYS; key++) {
        assign(layer, key, record.code[key]);
    }
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(orcakeys, "orcakeys", NULL, load_record, NULL, NULL);

void orca_keymap_load(void) { settings_load_subtree("orcakeys"); }

/* ---- Requests from the settings page. The reply replaces the request. ---- */

#define COMMAND_PROTOCOL 0x01
#define COMMAND_READ_KEY 0x04
#define COMMAND_WRITE_KEY 0x05
#define COMMAND_RESTORE 0x06
#define COMMAND_LAYER_COUNT 0x11
#define COMMAND_READ_BLOCK 0x12

#define PROTOCOL_VERSION 12
#define BLOCK_HEADER 4 /* command, offset (2 bytes), size */

static bool read_or_write_key(uint8_t *data) {
    const uint8_t layer = data[1], row = data[2], column = data[3];
    const uint32_t key = row * COLUMNS + column;

    if (layer >= LAYERS || column >= COLUMNS || key >= ORCA_KEYS) {
        return false;
    }
    if (data[0] == COMMAND_WRITE_KEY) {
        if (!assign(layer, key, sys_get_be16(&data[4]))) {
            return false;
        }
        save_later(BIT(layer));
    }
    sys_put_be16(in_use[layer][key], &data[4]);
    return true;
}

/* The keymap as one run of big-endian numbers, layer after layer. */
static bool read_block(uint8_t *data, uint8_t length) {
    const uint32_t offset = sys_get_be16(&data[1]);
    const uint8_t size = data[3];

    if (size > length - BLOCK_HEADER) {
        return false;
    }
    for (uint32_t i = 0; i < size; i++) {
        const uint32_t at = offset + i;
        const uint32_t index = at / 2;
        const uint16_t code = index < LAYERS * ORCA_KEYS
                                  ? in_use[index / ORCA_KEYS][index % ORCA_KEYS]
                                  : ORCA_CODE_NONE;

        data[BLOCK_HEADER + i] = at % 2 ? code & 0xFF : code >> 8;
    }
    return true;
}

static void restore_all(void) {
    for (int layer = 0; layer < LAYERS; layer++) {
        for (int key = 0; key < ORCA_KEYS; key++) {
            assign(layer, key, from_file[layer][key]);
        }
    }
    save_later(BIT_MASK(LAYERS));
}

bool orca_keymap_command(uint8_t *data, uint8_t length) {
    switch (data[0]) {
    case COMMAND_PROTOCOL:
        sys_put_be16(PROTOCOL_VERSION, &data[1]);
        return true;
    case COMMAND_READ_KEY:
    case COMMAND_WRITE_KEY:
        return read_or_write_key(data);
    case COMMAND_RESTORE:
        restore_all();
        return true;
    case COMMAND_LAYER_COUNT:
        data[1] = LAYERS;
        return true;
    case COMMAND_READ_BLOCK:
        return read_block(data, length);
    default:
        return false;
    }
}
