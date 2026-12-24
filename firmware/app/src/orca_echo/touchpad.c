/*
 * SPDX-License-Identifier: 0BSD
 *
 * One-axis touch pad on the right half of the Keychron Orca echo.
 *
 * The controller answers at I2C address 0x2d. Register 0x00 holds a 16-bit
 * little-endian finger position, 0 meaning no finger, and INT is low while touched.
 * Step size, tap limits and the key position used for taps were read from the stock
 * 1.0.1 image. Stock re-initialises the I2C block at 40 kHz before every read; this
 * toggles the GPIOs at a similar speed instead, always open drain.
 *
 *   SDA P2_6 (GPIOA27)   SCL P2_7 (GPIOA28)   INT P8_0 (GPIOA16)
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

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

#include "orca_echo.h"

#define PIN_INT 16
#define PIN_SDA 27
#define PIN_SCL 28

#define TOUCH_ADDR 0x2D
#define REG_POSITION 0x00

#define I2C_HALF_PERIOD_US 12
#define I2C_STRETCH_LIMIT_US 1000

#define IDLE_POLL_MS 5
#define TOUCH_POLL_MS 15
#define RELEASE_ZERO_READS 3

#define MAX_NOTCHES_PER_READ 2
#define WHEEL_SIGN (-1) /* not known from the image, to be confirmed on hardware */

#define TAP_POSITION 7
#define TAP_MAX_TRAVEL 24
#define TAP_MAX_NOTCHES 1
#define TAP_MAX_MS 450
#define TAP_PRESS_MS 20

/* A finger that lay still this long before it left meant to stop. */
#define REST_BEFORE_LIFT_MS 60

#define DIAG_REVISION 1

enum touch_state { TP_STARTING, TP_NO_ANSWER, TP_RUNNING, TP_PIN_ERROR };

/* Finger units for each wheel notch, by speed setting. */
static const uint8_t units_per_notch[] = {12, 9, 6, 4, 3};

static const struct device *const port_a = DEVICE_DT_GET(DT_NODELABEL(gpioa));

static struct {
    uint8_t state;
    uint16_t position;
    uint16_t min;
    uint16_t max;
    uint16_t touches;
    uint16_t taps;
    int32_t notches;
    uint32_t reads;
    uint32_t errors;
} diag = {.min = UINT16_MAX};

/* ---- Open-drain I2C: a line is pulled low by making it an output, never driven high ---- */

static void line_release(uint32_t pin, bool release) {
    /* The key scan shares GPIOA, so the read-modify-write must not be interrupted. */
    const uint32_t key = irq_lock();

    if (release) {
        GPIOA->GPIO_DDR &= ~BIT(pin);
    } else {
        GPIOA->GPIO_DDR |= BIT(pin);
    }
    irq_unlock(key);
}

static bool line_high(uint32_t pin) { return GPIOA->GPIO_PAD_STATE & BIT(pin); }

static bool scl_rise(void) {
    line_release(PIN_SCL, true);
    for (int us = 0; !line_high(PIN_SCL); us++) {
        if (us >= I2C_STRETCH_LIMIT_US) {
            return false;
        }
        k_busy_wait(1);
    }
    k_busy_wait(I2C_HALF_PERIOD_US);
    return true;
}

static void scl_fall(void) {
    line_release(PIN_SCL, false);
    k_busy_wait(I2C_HALF_PERIOD_US);
}

/* Leaves SCL low. Works as a repeated start as well. */
static bool i2c_start(void) {
    line_release(PIN_SDA, true);
    k_busy_wait(I2C_HALF_PERIOD_US);
    if (!scl_rise() || !line_high(PIN_SDA)) {
        return false;
    }
    line_release(PIN_SDA, false);
    k_busy_wait(I2C_HALF_PERIOD_US);
    scl_fall();
    return true;
}

static void i2c_stop(void) {
    line_release(PIN_SDA, false);
    k_busy_wait(I2C_HALF_PERIOD_US);
    (void)scl_rise();
    line_release(PIN_SDA, true);
    k_busy_wait(I2C_HALF_PERIOD_US);
}

/* Returns true if the byte was acknowledged. */
static bool i2c_put(uint8_t value) {
    for (int bit = 7; bit >= 0; bit--) {
        line_release(PIN_SDA, value & BIT(bit));
        if (!scl_rise()) {
            return false;
        }
        scl_fall();
    }
    line_release(PIN_SDA, true);
    if (!scl_rise()) {
        return false;
    }
    const bool ack = !line_high(PIN_SDA);
    scl_fall();
    return ack;
}

static bool i2c_get(uint8_t *value, bool ack) {
    *value = 0;
    line_release(PIN_SDA, true);
    for (int bit = 7; bit >= 0; bit--) {
        if (!scl_rise()) {
            return false;
        }
        if (line_high(PIN_SDA)) {
            *value |= BIT(bit);
        }
        scl_fall();
    }
    line_release(PIN_SDA, !ack);
    if (!scl_rise()) {
        return false;
    }
    scl_fall();
    line_release(PIN_SDA, true);
    return true;
}

/* Free a device left in the middle of a read, for example by a reset. */
static void i2c_recover(void) {
    line_release(PIN_SDA, true);
    for (int i = 0; i < 9 && !line_high(PIN_SDA); i++) {
        scl_fall();
        if (!scl_rise()) {
            return;
        }
    }
    scl_fall();
    i2c_stop();
}

static bool touch_read(uint16_t *position) {
    uint8_t raw[2];
    const bool ok = i2c_start() && i2c_put(TOUCH_ADDR << 1) && i2c_put(REG_POSITION) &&
                    i2c_start() && i2c_put((TOUCH_ADDR << 1) | 1) && i2c_get(&raw[0], true) &&
                    i2c_get(&raw[1], false);
    i2c_stop();

    diag.reads++;
    if (!ok) {
        diag.errors++;
        i2c_recover();
        return false;
    }
    *position = sys_get_le16(raw);
    diag.position = *position;
    return true;
}

/* ---- Taps act as an ordinary key, so the keymap and Launcher can remap them ---- */

static void raise_tap(bool pressed) {
    raise_zmk_position_state_changed(
        (struct zmk_position_state_changed){.source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
                                            .position = TAP_POSITION,
                                            .state = pressed,
                                            .timestamp = k_uptime_get()});
}

static void tap_release_handler(struct k_work *work) { raise_tap(false); }
static K_WORK_DELAYABLE_DEFINE(tap_release_work, tap_release_handler);

static void tap_press_handler(struct k_work *work) {
    raise_tap(true);
    k_work_schedule(&tap_release_work, K_MSEC(TAP_PRESS_MS));
}
static K_WORK_DEFINE(tap_press_work, tap_press_handler);

void orca_touch_scroll(int32_t notches, bool left) {
    const bool reverse = orca_config.flags & (left ? ORCA_FLAG_REVERSE_L : ORCA_FLAG_REVERSE_R);

    orca_pointer_add_wheel(notches * (reverse ? -WHEEL_SIGN : WHEEL_SIGN));
}

/* ---- Gesture ---- */

/* Notches between the finger and those already sent, with the stock hysteresis. */
static int32_t new_notches(int32_t travel, int32_t sent, int32_t units) {
    const int32_t rest = travel - sent * units;

    if (rest > units + 3) {
        return (rest - 4) / units;
    }
    if (rest < -(units + 3)) {
        return (rest + 4) / units;
    }
    return 0;
}

static void track_touch(void) {
    const int64_t began = k_uptime_get();
    const int32_t units = units_per_notch[orca_config.touch_speed_r];
    int64_t last_seen = began;
    uint16_t min = UINT16_MAX;
    uint16_t max = 0;
    int32_t start = 0;
    int32_t sent = 0;
    uint32_t total = 0;
    int samples = 0;
    int zeros = 0;
    /* As on a Mac, a touch that stops the page does nothing else. */
    const bool pad_glided = orca_pad_stop();
    const bool stopped_page = orca_ball_scroll_stop() || pad_glided;
    int64_t last_moved = began;

    while (!line_high(PIN_INT) && zeros < RELEASE_ZERO_READS) {
        uint16_t position = 0;

        if (touch_read(&position)) {
            diag.state = TP_RUNNING;
        }
        if (position == 0) {
            zeros++;
        } else {
            zeros = 0;
            last_seen = k_uptime_get();
            min = MIN(min, position);
            max = MAX(max, position);
            diag.min = MIN(diag.min, position);
            diag.max = MAX(diag.max, position);

            /* The first reading after contact is unsettled, so travel starts at the next. */
            if (++samples == 2) {
                start = position;
            } else if (samples > 2) {
                const int32_t notches = new_notches(position - start, sent, units);

                if (notches) {
                    const int32_t step =
                        CLAMP(notches, -MAX_NOTCHES_PER_READ, MAX_NOTCHES_PER_READ);

                    sent += notches;
                    last_moved = last_seen;
                    total += abs(step);
                    diag.notches += step;
                    orca_pad_moved(step, false);
                }
            }
        }
        k_msleep(TOUCH_POLL_MS);
    }

    if (samples == 0) {
        return;
    }
    diag.touches++;
    if (last_seen - last_moved <= REST_BEFORE_LIFT_MS) {
        orca_pad_let_go(false);
    }
    if (!stopped_page && (orca_config.flags & ORCA_FLAG_TAP_R) && last_seen - began <= TAP_MAX_MS && max - min <= TAP_MAX_TRAVEL &&
        total <= TAP_MAX_NOTCHES) {
        diag.taps++;
        k_work_submit(&tap_press_work);
    }
}

static void touchpad_thread(void *a, void *b, void *c) {
    uint16_t position;

    k_msleep(300);

    if (!device_is_ready(port_a) || gpio_pin_configure(port_a, PIN_INT, GPIO_INPUT | GPIO_PULL_UP) ||
        gpio_pin_configure(port_a, PIN_SDA, GPIO_OUTPUT_HIGH | GPIO_PULL_UP) ||
        gpio_pin_configure(port_a, PIN_SCL, GPIO_OUTPUT_HIGH | GPIO_PULL_UP)) {
        diag.state = TP_PIN_ERROR;
        return;
    }
    line_release(PIN_SDA, true);
    line_release(PIN_SCL, true);

    /* From here on, making either pin an output pulls it low. */
    const uint32_t key = irq_lock();
    GPIOA->GPIO_DR &= ~(BIT(PIN_SDA) | BIT(PIN_SCL));
    irq_unlock(key);

    i2c_recover();
    /* The chip may sleep until touched, so silence here is only recorded. */
    diag.state = touch_read(&position) ? TP_RUNNING : TP_NO_ANSWER;

    while (true) {
        k_msleep(IDLE_POLL_MS);
        if (!line_high(PIN_INT)) {
            track_touch();
        }
    }
}

K_THREAD_DEFINE(orca_touchpad, 1024, touchpad_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

void orca_touch_diag(uint8_t *data) {
    data[1] = DIAG_REVISION;
    data[2] = diag.state;
    data[3] = line_high(PIN_INT) | line_high(PIN_SDA) << 1 | line_high(PIN_SCL) << 2;
    sys_put_le16(diag.position, &data[4]);
    sys_put_le16(diag.min, &data[6]);
    sys_put_le16(diag.max, &data[8]);
    sys_put_le16(diag.touches, &data[10]);
    sys_put_le16(diag.taps, &data[12]);
    sys_put_le32(diag.notches, &data[14]);
    sys_put_le32(diag.reads, &data[18]);
    sys_put_le32(diag.errors, &data[22]);
}
