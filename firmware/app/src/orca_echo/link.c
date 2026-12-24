/*
 * SPDX-License-Identifier: 0BSD
 *
 * UART link between U1 (this firmware) and U2, which owns the radio to the left half.
 * U2 and the left half keep their stock firmware. Protocol read from the stock 1.0.1 image:
 *
 *   AA | len = payload + 1 | command | sequence | payload (0..35) | CRC-8 (poly 07, init FF)
 *
 * The CRC covers len to the end of the payload. Every frame except an acknowledgement is
 * answered with command A0 carrying the same sequence number, and is repeated after 20 ms
 * without one, up to three times in all.
 *
 *   UART2, 1 Mbps: TX P3_0, RX P3_1 (shared with the J1 recovery pads)
 */
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

#include "orca_echo.h"

#define FRAME_START 0xAA
#define MAX_PAYLOAD 35

#define CMD_ACK 0xA0
#define CMD_CONNECTED 0xA2
#define CMD_DISCONNECTED 0xA3
#define CMD_KEYS 0xA4
#define CMD_SENSOR 0xA5
#define CMD_BEHAVIOR 0xA6
#define CMD_TIMEOUTS 0xA8
#define CMD_HOST_READY 0xA9
#define CMD_START 0xC0
#define CMD_HOLD 0xC5 /* U2 asks for silence until it speaks again */
#define CMD_FIRST 0xA0
#define CMD_LAST 0xCA

#define BOOT_DELAY_MS 1000
#define CONNECT_DELAY_MS 300
#define ACK_TIMEOUT_MS 20
#define MAX_SENDS 3

#define KEY_BYTES 16
#define COLUMNS 14
#define LEFT_COLUMNS 7
#define KEY_ROWS 4

#define SENSOR_ENTRY_SIZE 10
#define SENSOR_LEFT_PAD 1    /* any other index is the thumb wheel */
#define WHEEL_NOTCH_DEGREES 18
#define MAX_NOTCHES 100 /* a larger value2 is part of a degree */
#define SENSOR_KINDS 4
/* On USB, stock tells the left half to stay awake for two hours. */
#define LEFT_IDLE_S 7200
#define LEFT_SLEEP_S 7205

#define DIAG_REVISION 1

static const struct device *const uart = DEVICE_DT_GET(DT_NODELABEL(uart2));

struct frame {
    uint8_t command;
    uint8_t length;
    uint8_t payload[MAX_PAYLOAD];
};

K_MSGQ_DEFINE(tx_queue, sizeof(struct frame), 8, 1);
RING_BUF_DECLARE(rx_ring, 512);

static struct {
    uint32_t frames;
    uint32_t bad;
    uint16_t timeouts;
    uint16_t acks;
    uint8_t sensor_counts[SENSOR_KINDS];
    uint16_t sensor_frames;
    uint8_t last_command;
    uint8_t seen[6]; /* one bit per command from A0 */
    uint8_t sensor_length;
    uint8_t sensor[12];
} diag;

/* Everything below runs on the system work queue, except the interrupt handler. */
static bool connected;
static bool hold;
static uint8_t keys[KEY_BYTES];

/* ---- Sending ---- */

static struct frame active;
static uint8_t active_sequence;
static uint8_t active_sends; /* 0 when nothing is waiting for an acknowledgement */
static uint8_t next_sequence;

static void send_raw(uint8_t command, uint8_t sequence, const uint8_t *payload, uint8_t length) {
    uint8_t raw[MAX_PAYLOAD + 5] = {FRAME_START, length + 1, command, sequence};

    if (length) {
        memcpy(&raw[4], payload, length);
    }
    raw[4 + length] = crc8(&raw[1], length + 3, 0x07, 0xFF, false);
    for (int i = 0; i < length + 5; i++) {
        uart_poll_out(uart, raw[i]);
    }
}

static void tx_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tx_work, tx_handler);

static void tx_handler(struct k_work *work) {
    if (active_sends >= MAX_SENDS) {
        diag.timeouts++;
        active_sends = 0;
    }
    if (active_sends == 0) {
        if (hold || k_msgq_get(&tx_queue, &active, K_NO_WAIT)) {
            return;
        }
        active_sequence = next_sequence++;
    }
    active_sends++;
    send_raw(active.command, active_sequence, active.payload, active.length);
    k_work_schedule(&tx_work, K_MSEC(ACK_TIMEOUT_MS));
}

static void queue_frame(uint8_t command, const void *payload, uint8_t length) {
    struct frame frame = {.command = command, .length = length};

    if (length) {
        memcpy(frame.payload, payload, length);
    }
    if (k_msgq_put(&tx_queue, &frame, K_NO_WAIT)) {
        diag.timeouts++;
    }
    /* Leaves a running acknowledgement timer alone. */
    k_work_schedule(&tx_work, K_NO_WAIT);
}

static void boot_handler(struct k_work *work) {
    const uint8_t ready = 1;

    for (int i = 0; i < 3; i++) {
        queue_frame(CMD_HOST_READY, &ready, sizeof(ready));
    }
    queue_frame(CMD_START, NULL, 0);
}
static K_WORK_DELAYABLE_DEFINE(boot_work, boot_handler);

static void touch_config_handler(struct k_work *work) {
    uint8_t touch[19] = {0};

    if (!connected) {
        return; /* sent on connection instead */
    }
    sys_put_le32(orca_config.touch_speed_l, &touch[2]);
    sys_put_le32(!!(orca_config.flags & ORCA_FLAG_TAP_L), &touch[6]);
    strcpy((char *)&touch[10], "np_touch");
    queue_frame(CMD_BEHAVIOR, touch, sizeof(touch));
}
static K_WORK_DELAYABLE_DEFINE(touch_config_work, touch_config_handler);

/* Waits for a slider in the settings page to come to rest. */
void orca_link_config_changed(void) { k_work_reschedule(&touch_config_work, K_MSEC(200)); }

/* Settings the left half expects after it connects. */
static void connect_handler(struct k_work *work) {
    uint8_t timeouts[4];

    sys_put_le16(LEFT_IDLE_S, &timeouts[0]);
    sys_put_le16(LEFT_SLEEP_S, &timeouts[2]);
    queue_frame(CMD_TIMEOUTS, timeouts, sizeof(timeouts));
    touch_config_handler(NULL);
}
static K_WORK_DELAYABLE_DEFINE(connect_work, connect_handler);

/* ---- Receiving ---- */

static bool is_left_key(uint32_t position) {
    return position / COLUMNS < KEY_ROWS && position % COLUMNS < LEFT_COLUMNS;
}

static void update_keys(const uint8_t *fresh) {
    for (uint32_t position = 0; position < KEY_BYTES * 8; position++) {
        const uint8_t mask = BIT(position % 8);
        const bool pressed = fresh[position / 8] & mask;

        if (pressed == !!(keys[position / 8] & mask)) {
            continue;
        }
        WRITE_BIT(keys[position / 8], position % 8, pressed);
        if (is_left_key(position)) {
            raise_zmk_position_state_changed((struct zmk_position_state_changed){
                .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
                .position = position,
                .state = pressed,
                .timestamp = k_uptime_get()});
        }
    }
}

static void release_keys(void) {
    const uint8_t none[KEY_BYTES] = {0};

    update_keys(none);
}

/* Sensor index, entry count, then entries of value1, value2 and a 16-bit channel. */
static void handle_sensor(const uint8_t *payload, uint8_t length) {
    diag.sensor_frames++;
    diag.sensor_length = length;
    memset(diag.sensor, 0, sizeof(diag.sensor));
    memcpy(diag.sensor, payload, MIN(length, sizeof(diag.sensor)));

    if (length < 2 + SENSOR_ENTRY_SIZE || payload[1] == 0) {
        return;
    }
    const int32_t value1 = sys_get_le32(&payload[2]);
    const int32_t value2 = sys_get_le32(&payload[6]);

    diag.sensor_counts[MIN(payload[0], SENSOR_KINDS - 1)]++;
    if (payload[0] == SENSOR_LEFT_PAD) {
        if (value1 == 0) {
            const int32_t notches = CLAMP(value2, -8, 8);

            if (notches) {
                orca_pad_moved(notches, true);
            }
        }
        return;
    }
    /* As in stock: whole notches come in value2 alone, otherwise the values are degrees
     * and millionths of a degree. */
    if (value1 == 0 && IN_RANGE(value2, -MAX_NOTCHES, MAX_NOTCHES)) {
        orca_wheel_turn(CLAMP(value2, -8, 8));
        return;
    }
    static int32_t angle; /* thousandths of a degree not yet used */

    angle += CLAMP(value1, -360, 360) * 1000 + value2 / 1000;
    const int32_t notches = angle / (WHEEL_NOTCH_DEGREES * 1000);

    if (notches) {
        angle -= notches * WHEEL_NOTCH_DEGREES * 1000;
        orca_wheel_turn(notches);
    }
}

static void handle_frame(uint8_t command, uint8_t sequence, const uint8_t *payload,
                         uint8_t length) {
    static int32_t last = -1;

    diag.frames++;
    diag.last_command = command;
    diag.seen[(command - CMD_FIRST) / 8] |= BIT((command - CMD_FIRST) % 8);

    if (command == CMD_ACK) {
        if (active_sends && sequence == active_sequence) {
            diag.acks++;
            active_sends = 0;
            k_work_reschedule(&tx_work, K_NO_WAIT);
        }
        return;
    }

    send_raw(CMD_ACK, sequence, NULL, 0);
    if (hold && command != CMD_HOLD) {
        hold = false;
        k_work_schedule(&tx_work, K_NO_WAIT);
    }
    /* A repeat of the previous frame means our acknowledgement was lost. */
    if (last == (command << 8 | sequence)) {
        return;
    }
    last = command << 8 | sequence;

    switch (command) {
    case CMD_CONNECTED:
        connected = true;
        k_work_reschedule(&connect_work, K_MSEC(CONNECT_DELAY_MS));
        break;
    case CMD_DISCONNECTED:
        connected = false;
        k_work_cancel_delayable(&connect_work);
        release_keys();
        break;
    case CMD_KEYS: {
        uint8_t fresh[KEY_BYTES] = {0};

        memcpy(fresh, payload, MIN(length, sizeof(fresh)));
        update_keys(fresh);
        break;
    }
    case CMD_SENSOR:
        handle_sensor(payload, length);
        break;
    case CMD_HOLD:
        hold = true;
        break;
    default:
        break;
    }
}

static void rx_byte(uint8_t byte) {
    static uint8_t raw[MAX_PAYLOAD + 5];
    static uint8_t used;

    if (used == 0 && byte != FRAME_START) {
        return;
    }
    raw[used++] = byte;

    if ((used == 2 && (byte == 0 || byte > MAX_PAYLOAD + 1)) ||
        (used == 3 && (byte < CMD_FIRST || byte > CMD_LAST))) {
        diag.bad++;
        used = byte == FRAME_START;
        return;
    }
    if (used < 2 || used < raw[1] + 4) {
        return;
    }
    const uint8_t length = raw[1] - 1;

    used = 0;
    if (crc8(&raw[1], length + 3, 0x07, 0xFF, false) != raw[4 + length]) {
        diag.bad++;
        return;
    }
    handle_frame(raw[2], raw[3], &raw[4], length);
}

static void rx_handler(struct k_work *work) {
    uint8_t chunk[32];
    uint32_t count;

    while ((count = ring_buf_get(&rx_ring, chunk, sizeof(chunk))) > 0) {
        for (uint32_t i = 0; i < count; i++) {
            rx_byte(chunk[i]);
        }
    }
}
static K_WORK_DEFINE(rx_work, rx_handler);

static void uart_isr(const struct device *dev, void *user_data) {
    uint8_t chunk[16];
    int count;

    if (!uart_irq_update(dev)) {
        return;
    }
    while (uart_irq_rx_ready(dev) && (count = uart_fifo_read(dev, chunk, sizeof(chunk))) > 0) {
        (void)ring_buf_put(&rx_ring, chunk, count);
        k_work_submit(&rx_work);
    }
}

static int link_init(void) {
    if (!device_is_ready(uart)) {
        return -ENODEV;
    }
    uart_irq_rx_disable(uart);
    uart_irq_tx_disable(uart);
    uart_irq_callback_user_data_set(uart, uart_isr, NULL);
    uart_irq_rx_enable(uart);
    k_work_schedule(&boot_work, K_MSEC(BOOT_DELAY_MS));
    return 0;
}
SYS_INIT(link_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* ---- Diagnostics ---- */

void orca_link_diag(uint8_t *data) {
    data[1] = DIAG_REVISION;
    data[2] = connected | hold << 1;
    data[3] = diag.last_command;
    sys_put_le32(diag.frames, &data[4]);
    sys_put_le32(diag.bad, &data[8]);
    sys_put_le16(diag.timeouts, &data[12]);
    sys_put_le16(diag.acks, &data[14]);
    memcpy(&data[16], keys, sizeof(keys));
}

void orca_link_sensor_diag(uint8_t *data) {
    data[1] = DIAG_REVISION;
    memcpy(&data[2], diag.seen, sizeof(diag.seen));
    sys_put_le16(diag.sensor_frames, &data[8]);
    data[10] = diag.sensor_length;
    memcpy(&data[11], diag.sensor, sizeof(diag.sensor));
    memcpy(&data[23], diag.sensor_counts, sizeof(diag.sensor_counts));
}
