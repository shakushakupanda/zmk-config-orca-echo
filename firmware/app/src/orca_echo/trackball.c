/*
 * SPDX-License-Identifier: 0BSD
 *
 * PixArt PAW3222 trackball on the right half of the Keychron Orca echo.
 *
 * The sensor uses 3-wire SPI (one shared data line). Keychron's stock firmware
 * drives it with an RTL8762G block that has no driver in the public tree, so this
 * one toggles the GPIOs directly. Pins, register values, the 800 CPI default and
 * the 65 degree mounting angle were read from the stock 1.0.1 image.
 *
 *   SCLK P4_0 (GPIOB5)   SDIO P4_1 (GPIOB6)   CS P4_3 (GPIOB8)   MOTION P0_6 (GPIOA6)
 */
/* Before Zephyr's gpio.h, whose GPIO_INT_* macros clash with this header's enums. */
#include "rtl_gpio.h"

#include <stdlib.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_device.h>

#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/ppt/keyboard_ppt_app.h>
#include <zmk/usb.h>

#include "orca_echo.h"

#define PIN_SCLK 5
#define PIN_SDIO 6
#define PIN_CS 8
#define PIN_MOTION 6 /* on GPIOA */

#define REG_ID1 0x00
#define REG_ID2 0x01
#define REG_MOTION 0x02
#define REG_DELTA_X 0x03
#define REG_DELTA_Y 0x04
#define REG_CONFIG 0x06
#define REG_WRITE_PROTECT 0x09
#define REG_CPI_X 0x0D
#define REG_CPI_Y 0x0E
#define REG_DELTA_XY_HI 0x12

#define PAW3222_ID1 0x30
#define MOTION_DETECTED BIT(7)
#define MOTION_INVALID (BIT(3) | BIT(4)) /* stock discards samples with these set */
#define WRITE_UNLOCK 0x5A

#define MOUNTING_ANGLE 65
#define ANGLE_SCALE 1000

/* A pause this long restarts the distance needed to activate the mouse layer. */
#define MOTION_GAP_MS 300

#define DIAG_COMMAND 0xD0
#define DIAG_COMMAND_TOUCH 0xD1
#define DIAG_COMMAND_LINK 0xD2
#define DIAG_COMMAND_LINK_SENSOR 0xD3
#define DIAG_COMMAND_HOST_OS 0xDA
#define DIAG_COMMAND_WIRELESS 0xE2
#define DIAG_COMMAND_RADIO_PAIR 0xE3
#define CONFIG_COMMAND_FIRST 0xD4
#define CONFIG_COMMAND_LAST 0xD9
#define DIAG_REVISION 2 /* 2 added the totals at byte 21 */

enum trackball_state { TB_STARTING, TB_NOT_FOUND, TB_RUNNING, TB_PIN_ERROR };

static const struct device *const port_a = DEVICE_DT_GET(DT_NODELABEL(gpioa));
static const struct device *const port_b = DEVICE_DT_GET(DT_NODELABEL(gpiob));

static struct {
    uint8_t state;
    uint8_t id1;
    uint8_t id2;
    uint8_t cpi_x;
    uint8_t cpi_y;
    uint8_t last_motion;
    int16_t last_dx;
    int16_t last_dy;
    uint32_t samples;
    uint32_t send_errors;
    /* All motion so far as the sensor sees it, before the rotation. They wrap around. */
    uint32_t total_x;
    uint32_t total_y;
} diag;

/* Written by the sensor threads, drained by the system work queue. */
static atomic_t pending_x;
static atomic_t pending_y;
static atomic_t pending_wheel;
static atomic_t pending_pan;
static atomic_t config_changed = ATOMIC_INIT(1);

/* ---- 3-wire SPI, mode 3: clock idles high, data is sampled on the rising edge ---- */

static void port_b_write(uint32_t pin, bool high) {
    /* The key scan shares GPIOB, so the read-modify-write must not be interrupted. */
    const uint32_t key = irq_lock();

    if (high) {
        GPIOB->GPIO_DR |= BIT(pin);
    } else {
        GPIOB->GPIO_DR &= ~BIT(pin);
    }
    irq_unlock(key);
}

static void sdio_output(bool output) {
    const uint32_t key = irq_lock();

    if (output) {
        GPIOB->GPIO_DDR |= BIT(PIN_SDIO);
    } else {
        GPIOB->GPIO_DDR &= ~BIT(PIN_SDIO);
    }
    irq_unlock(key);
}

static void spi_put(uint8_t value) {
    for (int bit = 7; bit >= 0; bit--) {
        port_b_write(PIN_SCLK, false);
        port_b_write(PIN_SDIO, value & BIT(bit));
        k_busy_wait(1);
        port_b_write(PIN_SCLK, true);
        k_busy_wait(1);
    }
}

static uint8_t spi_get(void) {
    uint8_t value = 0;

    for (int bit = 7; bit >= 0; bit--) {
        port_b_write(PIN_SCLK, false);
        k_busy_wait(1);
        port_b_write(PIN_SCLK, true);
        if (GPIOB->GPIO_PAD_STATE & BIT(PIN_SDIO)) {
            value |= BIT(bit);
        }
        k_busy_wait(1);
    }
    return value;
}

static void reg_write(uint8_t reg, uint8_t value) {
    port_b_write(PIN_CS, false);
    k_busy_wait(1);
    spi_put(reg | BIT(7));
    spi_put(value);
    k_busy_wait(1);
    port_b_write(PIN_CS, true);
    k_busy_wait(2);
}

static uint8_t reg_read(uint8_t reg) {
    port_b_write(PIN_CS, false);
    k_busy_wait(1);
    spi_put(reg);
    sdio_output(false);
    k_busy_wait(2);
    const uint8_t value = spi_get();
    port_b_write(PIN_CS, true);
    k_busy_wait(1);
    sdio_output(true);
    k_busy_wait(1);
    return value;
}

/* ---- Sensor ---- */

/* Order and values as in the stock firmware. */
static const uint8_t init_sequence[][2] = {
    {0x09, 0x5A}, {0x0A, 0x7F}, {0x0D, 0x23}, {0x0E, 0x24}, {0x19, 0x04}, {0x2B, 0x6D},
    {0x30, 0x2E}, {0x5C, 0xD3}, {0x7F, 0x01}, {0x06, 0x14}, {0x31, 0x25}, {0x34, 0xC4},
    {0x36, 0xCC}, {0x37, 0x42}, {0x38, 0x01}, {0x3A, 0x76}, {0x3B, 0x34}, {0x42, 0x39},
    {0x43, 0xF2}, {0x44, 0x39}, {0x45, 0xF0}, {0x46, 0x12}, {0x47, 0x39}, {0x48, 0xE3},
    {0x49, 0x48}, {0x4A, 0xD3}, {0x4B, 0x98}, {0x64, 0x46}, {0x71, 0x28}, {0x72, 0x28},
    {0x7F, 0x00}, {0x09, 0x00},
};

static void sensor_set_cpi(uint16_t cpi) {
    reg_write(REG_WRITE_PROTECT, WRITE_UNLOCK);
    reg_write(REG_CPI_X, cpi / 29);
    reg_write(REG_CPI_Y, cpi / 30);
    reg_write(REG_WRITE_PROTECT, 0x00);
}

static bool sensor_init(void) {
    diag.id1 = reg_read(REG_ID1);
    diag.id2 = reg_read(REG_ID2);
    if (diag.id1 != PAW3222_ID1) {
        return false;
    }

    reg_write(REG_CONFIG, 0x80); /* soft reset */
    k_msleep(2);
    for (size_t i = 0; i < ARRAY_SIZE(init_sequence); i++) {
        reg_write(init_sequence[i][0], init_sequence[i][1]);
    }
    sensor_set_cpi(orca_config.cpi_100 * 100);

    diag.cpi_x = reg_read(REG_CPI_X);
    diag.cpi_y = reg_read(REG_CPI_Y);

    /* Reading these clears anything accumulated before start-up. */
    (void)reg_read(REG_MOTION);
    (void)reg_read(REG_DELTA_X);
    (void)reg_read(REG_DELTA_Y);
    (void)reg_read(REG_DELTA_XY_HI);
    return true;
}

static int16_t sign_extend_12(uint16_t value) {
    return (value & BIT(11)) ? (int16_t)(value | 0xF000) : (int16_t)(value & 0x0FFF);
}

/* Returns true if the ball moved. */
static bool sensor_read(int16_t *dx, int16_t *dy) {
    const uint8_t motion = reg_read(REG_MOTION);

    if (!(motion & MOTION_DETECTED)) {
        return false;
    }
    diag.last_motion = motion;

    const uint8_t x = reg_read(REG_DELTA_X);
    const uint8_t y = reg_read(REG_DELTA_Y);
    const uint8_t hi = reg_read(REG_DELTA_XY_HI);

    if (motion & MOTION_INVALID) {
        return false;
    }
    *dx = sign_extend_12(x | ((hi & 0xF0) << 4));
    *dy = sign_extend_12(y | ((hi & 0x0F) << 8));
    return *dx || *dy;
}

/* ---- Mouse layer: active while the ball moves and a little longer ---- */

static uint8_t held_layer; /* 0 when not active */
static void mouse_layer_off(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(mouse_layer_work, mouse_layer_off);

static void mouse_layer_off(struct k_work *work) {
    if (!held_layer) {
        return;
    }
    /* Never change layers under a button that is still down. */
    if (zmk_hid_get_mouse_report()->body.buttons) {
        k_work_schedule(&mouse_layer_work, K_MSEC(orca_config.mouse_timeout_50 * 50));
        return;
    }
    zmk_keymap_layer_deactivate(held_layer);
    held_layer = 0;
}

static void mouse_layer_motion(uint32_t distance) {
    static uint32_t travelled;
    static int64_t last;
    const int64_t now = k_uptime_get();
    const uint8_t layer = orca_config.mouse_layer;

    travelled = now - last > MOTION_GAP_MS ? distance : travelled + distance;
    last = now;

    if (!held_layer && layer && travelled >= orca_config.mouse_threshold &&
        !zmk_keymap_layer_active(layer)) {
        zmk_keymap_layer_activate(layer);
        held_layer = layer;
    }
    if (held_layer) {
        k_work_reschedule(&mouse_layer_work, K_MSEC(orca_config.mouse_timeout_50 * 50));
    }
}

/* ---- Reporting ---- */

/* Never wake or block on a host that is not listening. */
static bool host_listening(enum zmk_transport transport) {
    switch (transport) {
    case ZMK_TRANSPORT_USB:
        return zmk_usb_get_status() != USB_DC_SUSPEND &&
               zmk_usb_get_conn_state() == ZMK_USB_CONN_HID;
    case ZMK_TRANSPORT_BLE:
        return zmk_ble_active_profile_is_connected();
    case ZMK_TRANSPORT_PPT:
        return zmk_ppt_is_ready();
    default:
        return false;
    }
}

/* A Bluetooth link carries a report every 7.5 ms at best, the 2.4 GHz one far more often. Motion
 * adds up in between. */
#define BLUETOOTH_INTERVAL_MS 8
#define RADIO_INTERVAL_MS 2

/* The keyboard goes to sleep without this when only the ball is used. */
#define STAY_AWAKE_MS 5000
uint16_t zmk_battery_millivolts(void); /* src/battery.c */
void raise_active_event(void); /* src/activity.c */

static void stay_awake(void) {
    static int64_t last;
    const int64_t now = k_uptime_get();

    if (now - last > STAY_AWAKE_MS) {
        last = now;
        raise_active_event();
    }
}

/* Over Bluetooth a report waits for the next connection event, 7.5 to 15 ms apart. Queuing more
 * would only make the cursor lag, so motion adds up here until one of these has left. Two, as the
 * computer confirms one only at the event after it. */
#define IN_FLIGHT_MAX 2
#define IN_FLIGHT_LOST_MS 300

static atomic_t in_flight;
static uint32_t sent_at[IN_FLIGHT_MAX];
static uint8_t send_count;
static struct {
    uint32_t done;
    uint16_t last_ms;
    uint16_t longest_ms;
    uint16_t longest_gap_ms; /* between two looks at the sensor */
    uint16_t largest_step;   /* counts in one reading */
} wireless;

static void send_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(send_work, send_work_handler);

/* Called from src/hog.c for every mouse report, those of the buttons included. */
void orca_mouse_report_done(void) {
    const int waiting = atomic_get(&in_flight);

    if (waiting > 0) {
        const uint8_t oldest = (uint8_t)(send_count - waiting) % IN_FLIGHT_MAX;

        wireless.last_ms = MIN(k_uptime_get_32() - sent_at[oldest], UINT16_MAX);
        wireless.longest_ms = MAX(wireless.longest_ms, wireless.last_ms);
        atomic_dec(&in_flight);
    }
    wireless.done++;
    k_work_reschedule(&send_work, K_NO_WAIT);
}

static bool bluetooth_busy(void) {
    if (atomic_get(&in_flight) < IN_FLIGHT_MAX) {
        return false;
    }
    if (k_uptime_get_32() - sent_at[(uint8_t)(send_count - 1) % IN_FLIGHT_MAX] >
        IN_FLIGHT_LOST_MS) {
        atomic_clear(&in_flight); /* the connection was lost with them */
        return false;
    }
    return true;
}

static void send_work_handler(struct k_work *work) {
    const enum zmk_transport transport = zmk_endpoints_selected().transport;

    if (!host_listening(transport)) {
        atomic_clear(&pending_x);
        atomic_clear(&pending_y);
        atomic_clear(&pending_wheel);
        atomic_clear(&pending_pan);
        return;
    }

    if (transport == ZMK_TRANSPORT_BLE && bluetooth_busy()) {
        k_work_schedule(k_work_delayable_from_work(work), K_MSEC(IN_FLIGHT_LOST_MS));
        return;
    }
    /* The 2.4 GHz receiver takes 8 bits. */
    const int32_t limit = transport == ZMK_TRANSPORT_PPT ? 127 : INT16_MAX;
    const int32_t x = CLAMP((int32_t)atomic_get(&pending_x), -limit, limit);
    const int32_t y = CLAMP((int32_t)atomic_get(&pending_y), -limit, limit);
    const int32_t wheel = CLAMP((int32_t)atomic_get(&pending_wheel), -127, 127);
    const int32_t pan = CLAMP((int32_t)atomic_get(&pending_pan), -127, 127);

    if (!x && !y && !wheel && !pan) {
        return;
    }
    atomic_sub(&pending_x, x);
    atomic_sub(&pending_y, y);
    atomic_sub(&pending_wheel, wheel);
    atomic_sub(&pending_pan, pan);

    if (x || y) {
        mouse_layer_motion(abs(x) + abs(y));
    }

    /* Buttons are left alone so that dragging works. */
    struct zmk_hid_mouse_report *report = zmk_hid_get_mouse_report();
    report->body.d_x = x;
    report->body.d_y = y;
    report->body.d_wheel = wheel;
    report->body.d_acpan = pan;
    if (transport == ZMK_TRANSPORT_BLE) {
        sent_at[send_count++ % IN_FLIGHT_MAX] = k_uptime_get_32();
        atomic_inc(&in_flight);
    }
    if (zmk_endpoints_send_mouse_report()) {
        diag.send_errors++;
    }
    report->body.d_x = 0;
    report->body.d_y = 0;
    report->body.d_wheel = 0;
    report->body.d_acpan = 0;

    stay_awake();
    if (transport != ZMK_TRANSPORT_USB) {
        k_work_schedule(k_work_delayable_from_work(work), 
                        K_MSEC(transport == ZMK_TRANSPORT_BLE ? BLUETOOTH_INTERVAL_MS
                                                              : RADIO_INTERVAL_MS));
    } else if (atomic_get(&pending_x) || atomic_get(&pending_y) || atomic_get(&pending_wheel) ||
               atomic_get(&pending_pan)) {
        k_work_schedule(k_work_delayable_from_work(work), K_NO_WAIT);
    }
}

void orca_wireless_delay(uint8_t *data) {
    sys_put_le32(wireless.done, &data[0]);
    sys_put_le16(wireless.last_ms, &data[4]);
    sys_put_le16(wireless.longest_ms, &data[6]);
    sys_put_le16(wireless.longest_gap_ms, &data[8]);
    sys_put_le16(wireless.largest_step, &data[10]);
    wireless.longest_ms = 0;
    wireless.longest_gap_ms = 0;
    wireless.largest_step = 0;
}

void orca_pointer_move(int32_t x, int32_t y) {
    atomic_add(&pending_x, x);
    atomic_add(&pending_y, y);
    k_work_schedule(&send_work, K_NO_WAIT);
}

void orca_pointer_add_wheel(int32_t notches) {
    atomic_add(&pending_wheel, notches);
    k_work_schedule(&send_work, K_NO_WAIT);
}

void orca_pointer_add_pan(int32_t notches) {
    atomic_add(&pending_pan, notches);
    k_work_schedule(&send_work, K_NO_WAIT);
}

/* Sine scaled by 1000 for -180..360 degrees, within 0.2 % (Bhaskara's approximation). */
static int32_t sine(int32_t degrees) {
    if (degrees < 0) {
        return -sine(-degrees);
    }
    if (degrees > 180) {
        return -sine(degrees - 180);
    }
    const int32_t product = degrees * (180 - degrees);

    return (4 * product * ANGLE_SCALE) / (40500 - product);
}

void orca_trackball_config_changed(void) { atomic_set(&config_changed, 1); }

static bool scroll_layer_active(void) {
    const uint8_t first = orca_config.scroll_layer;
    const uint8_t second = orca_config.scroll_layer_2;

    return (first && zmk_keymap_layer_active(first)) || (second && zmk_keymap_layer_active(second));
}

/* Turn ball motion into notches along whichever axis dominates. */
static void ball_scroll(int32_t x, int32_t y) {
    static int32_t rest_x;
    static int32_t rest_y;
    const int32_t step = orca_config.scroll_step;

    if (abs(x) > abs(y)) {
        rest_x += x;
        rest_y = 0;
    } else {
        rest_y += y;
        rest_x = 0;
    }
    const int32_t pan = rest_x / step;
    const int32_t wheel = rest_y / step;

    if (!pan && !wheel) {
        return;
    }
    rest_x -= pan * step;
    rest_y -= wheel * step;

    /* Rolling down scrolls down, which is negative for a wheel. */
    const int32_t sign = (orca_config.flags & ORCA_FLAG_REVERSE_BALL) ? -1 : 1;
    atomic_add(&pending_wheel, -wheel * sign);
    atomic_add(&pending_pan, pan * sign);
    k_work_schedule(&send_work, K_NO_WAIT);
}

static void trackball_thread(void *a, void *b, void *c) {
    /* Fractions of a count lost to the rotation, carried to the next sample. */
    int32_t rest_x = 0;
    int32_t rest_y = 0;
    int32_t angle_sin = 0;
    int32_t angle_cos = 0;

    k_msleep(200);

    if (!device_is_ready(port_a) || !device_is_ready(port_b) ||
        gpio_pin_configure(port_b, PIN_CS, GPIO_OUTPUT_HIGH) ||
        gpio_pin_configure(port_b, PIN_SCLK, GPIO_OUTPUT_HIGH) ||
        gpio_pin_configure(port_b, PIN_SDIO, GPIO_OUTPUT_HIGH | GPIO_PULL_UP) ||
        gpio_pin_configure(port_a, PIN_MOTION, GPIO_INPUT | GPIO_PULL_UP)) {
        diag.state = TB_PIN_ERROR;
        return;
    }
    k_msleep(10);

    while (!sensor_init()) {
        diag.state = TB_NOT_FOUND;
        k_msleep(1000);
    }
    diag.state = TB_RUNNING;

    uint32_t looked = k_uptime_get_32();

    for (uint32_t tick = 0;; tick++) {
        int16_t dx, dy;

        k_msleep(1);
        const uint32_t now = k_uptime_get_32();

        wireless.longest_gap_ms = MAX(wireless.longest_gap_ms, MIN(now - looked, UINT16_MAX));
        looked = now;
        if (atomic_cas(&config_changed, 1, 0)) {
            const int32_t angle = MOUNTING_ANGLE + orca_config.angle;

            angle_sin = sine(angle);
            angle_cos = sine(90 + angle);
            sensor_set_cpi(orca_config.cpi_100 * 100);
            diag.cpi_x = reg_read(REG_CPI_X);
            diag.cpi_y = reg_read(REG_CPI_Y);
        }
        /* MOTION is low while data is waiting. The slow poll covers a missed level. */
        if ((GPIOA->GPIO_PAD_STATE & BIT(PIN_MOTION)) && tick % 64) {
            continue;
        }
        if (!sensor_read(&dx, &dy)) {
            continue;
        }
        diag.samples++;
        diag.last_dx = dx;
        diag.last_dy = dy;
        diag.total_x += dx;
        diag.total_y += dy;
        wireless.largest_step = MAX(wireless.largest_step, MAX(abs(dx), abs(dy)));

        rest_x += dx * angle_cos - dy * angle_sin;
        rest_y += dx * angle_sin + dy * angle_cos;
        const int32_t out_x = rest_x / ANGLE_SCALE;
        const int32_t out_y = rest_y / ANGLE_SCALE;
        rest_x -= out_x * ANGLE_SCALE;
        rest_y -= out_y * ANGLE_SCALE;

        if (!out_x && !out_y) {
            continue;
        }
        if (scroll_layer_active()) {
            ball_scroll(out_x, out_y);
        } else {
            atomic_add(&pending_x, out_x);
            atomic_add(&pending_y, out_y);
            k_work_schedule(&send_work, K_NO_WAIT);
        }
    }
}

/* Below every firmware thread, so a sensor fault can never starve USB or the key scan. */
K_THREAD_DEFINE(orca_trackball, 1024, trackball_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

/* ---- Diagnostics and settings for the settings page ---- */

bool orca_device_command(uint8_t *data, uint8_t length) {
    if (length < 32) {
        return false;
    }

    if (IN_RANGE(data[0], CONFIG_COMMAND_FIRST, CONFIG_COMMAND_LAST)) {
        orca_config_command(data);
        return true;
    }
    void (*fill)(uint8_t *data) = data[0] == DIAG_COMMAND_TOUCH         ? orca_touch_diag
                                  : data[0] == DIAG_COMMAND_LINK        ? orca_link_diag
                                  : data[0] == DIAG_COMMAND_LINK_SENSOR ? orca_link_sensor_diag
                                  : data[0] == DIAG_COMMAND_HOST_OS     ? orca_host_os_diag
                                  : data[0] == DIAG_COMMAND_WIRELESS    ? orca_wireless_diag
                                  : data[0] == DIAG_COMMAND_RADIO_PAIR  ? orca_radio_pair_diag
                                                                        : NULL;

    if (fill) {
        memset(&data[1], 0, length - 1);
        fill(data);
        return true;
    }
    if (data[0] != DIAG_COMMAND) {
        return false;
    }
    memset(&data[1], 0, length - 1);
    data[1] = DIAG_REVISION;
    data[2] = diag.state;
    data[3] = diag.id1;
    data[4] = diag.id2;
    data[5] = diag.cpi_x;
    data[6] = diag.cpi_y;
    data[7] = diag.last_motion;
    data[8] = !!(GPIOA->GPIO_PAD_STATE & BIT(PIN_MOTION));
    sys_put_le16(diag.last_dx, &data[9]);
    sys_put_le16(diag.last_dy, &data[11]);
    sys_put_le32(diag.samples, &data[13]);
    sys_put_le32(diag.send_errors, &data[17]);
    sys_put_le32(diag.total_x, &data[21]);
    sys_put_le32(diag.total_y, &data[25]);
    data[29] = MOUNTING_ANGLE;
    sys_put_le16(zmk_battery_millivolts(), &data[30]);
    return true;
}
