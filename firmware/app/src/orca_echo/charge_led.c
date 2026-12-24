/*
 * SPDX-License-Identifier: 0BSD
 *
 * Lights the red LED while the battery charges. Pins were read from the stock 1.0.1 image:
 *   red LED P9_0 (GPIOB21), low is on   LED supply P3_2 (GPIOA31), high is on
 *   charging P9_1 (GPIOB22), low while charging; set up by the direct key scan
 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include "orca_echo.h"

#define PIN_SUPPLY 31 /* on GPIOA */
#define PIN_RED 21    /* on GPIOB */
#define PIN_CHARGING 22

#define CHECK_MS 500

static const struct device *const port_a = DEVICE_DT_GET(DT_NODELABEL(gpioa));
static const struct device *const port_b = DEVICE_DT_GET(DT_NODELABEL(gpiob));

static void check_charging(struct k_work *work) {
    static bool was_on;
    const bool charging = gpio_pin_get_raw(port_b, PIN_CHARGING) == 0;
    const bool on = charging && !(orca_config.flags & ORCA_FLAG_NO_CHARGE_LED);

    if (on != was_on) {
        gpio_pin_set_raw(port_a, PIN_SUPPLY, on);
        gpio_pin_set_raw(port_b, PIN_RED, !on);
        was_on = on;
    }
    k_work_schedule(k_work_delayable_from_work(work), K_MSEC(CHECK_MS));
}
static K_WORK_DELAYABLE_DEFINE(check_work, check_charging);

static int charge_led_init(void) {
    if (!device_is_ready(port_a) || !device_is_ready(port_b) ||
        gpio_pin_configure(port_b, PIN_RED, GPIO_OUTPUT_HIGH) ||
        gpio_pin_configure(port_a, PIN_SUPPLY, GPIO_OUTPUT_LOW)) {
        return -EIO;
    }
    k_work_schedule(&check_work, K_MSEC(CHECK_MS));
    return 0;
}
SYS_INIT(charge_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
