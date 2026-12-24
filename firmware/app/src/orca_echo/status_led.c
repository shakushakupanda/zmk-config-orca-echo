/*
 * SPDX-License-Identifier: 0BSD
 *
 * The three status LEDs. Pins were read from the stock 1.0.1 image; all are on when low:
 *   Bluetooth P1_1 (GPIOA9)   2.4 GHz P1_0 (GPIOA8)   red P9_0 (GPIOB21)
 *   supply for all of them P3_2 (GPIOA31), high is on
 *   charging P9_1 (GPIOB22), low while charging; set up by the direct key scan
 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/led_state_changed.h>
#include <zmk/leds.h>

#include "orca_echo.h"

#define PIN_SUPPLY 31 /* on GPIOA */
#define PIN_BLUETOOTH 9
#define PIN_RADIO 8
#define PIN_RED 21 /* on GPIOB */
#define PIN_CHARGING 22

#define TICK_MS 100
#define IDLE_TICK_MS 500 /* while only charging has to be watched */
#define CONNECTED_TICKS 30

static const struct device *const port_a = DEVICE_DT_GET(DT_NODELABEL(gpioa));
static const struct device *const port_b = DEVICE_DT_GET(DT_NODELABEL(gpiob));

/* What the wireless LED in use shows, a LED_PEER_STATE_ value, and since how many ticks. */
static uint8_t wireless_state = LED_PEER_STATE_DISCONNECTED;
static uint8_t wireless_pin = PIN_BLUETOOTH;
static uint32_t ticks;

static bool wireless_lit(void) {
    switch (wireless_state) {
    case LED_PEER_STATE_PAIR:
        return ticks % 10 < 5; /* slow blinking */
    case LED_PEER_STATE_RECONN:
        return ticks % 4 < 2; /* fast blinking */
    case LED_PEER_STATE_CONNECTED:
        return ticks < CONNECTED_TICKS;
    default:
        return false;
    }
}

static void update(struct k_work *work) {
    const bool charging = gpio_pin_get_raw(port_b, PIN_CHARGING) == 0;
    const bool red = charging && !(orca_config.flags & ORCA_FLAG_NO_CHARGE_LED);
    const bool wireless = wireless_lit();
    const bool busy = wireless_state == LED_PEER_STATE_PAIR ||
                      wireless_state == LED_PEER_STATE_RECONN || wireless;

    gpio_pin_set_raw(port_a, PIN_BLUETOOTH, !(wireless && wireless_pin == PIN_BLUETOOTH));
    gpio_pin_set_raw(port_a, PIN_RADIO, !(wireless && wireless_pin == PIN_RADIO));
    gpio_pin_set_raw(port_b, PIN_RED, !red);
    gpio_pin_set_raw(port_a, PIN_SUPPLY, red || wireless);
    ticks++;
    k_work_reschedule(k_work_delayable_from_work(work), K_MSEC(busy ? TICK_MS : IDLE_TICK_MS));
}
static K_WORK_DELAYABLE_DEFINE(update_work, update);

static int on_wireless_state(const zmk_event_t *eh) {
    const struct zmk_led_state_changed *ev = as_zmk_led_state_changed(eh);

    if (ev && (ev->transport == ZMK_TRANSPORT_BLE || ev->transport == ZMK_TRANSPORT_PPT)) {
        const uint8_t pin = ev->transport == ZMK_TRANSPORT_BLE ? PIN_BLUETOOTH : PIN_RADIO;

        if (ev->led_state != wireless_state || pin != wireless_pin) {
            wireless_state = ev->led_state;
            wireless_pin = pin;
            ticks = 0;
            k_work_reschedule(&update_work, K_NO_WAIT);
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(orca_status_led, on_wireless_state);
ZMK_SUBSCRIPTION(orca_status_led, zmk_led_state_changed);

static int status_led_init(void) {
    if (!device_is_ready(port_a) || !device_is_ready(port_b) ||
        gpio_pin_configure(port_b, PIN_RED, GPIO_OUTPUT_HIGH) ||
        gpio_pin_configure(port_a, PIN_BLUETOOTH, GPIO_OUTPUT_HIGH) ||
        gpio_pin_configure(port_a, PIN_RADIO, GPIO_OUTPUT_HIGH) ||
        gpio_pin_configure(port_a, PIN_SUPPLY, GPIO_OUTPUT_LOW)) {
        return -EIO;
    }
    k_work_schedule(&update_work, K_MSEC(IDLE_TICK_MS));
    return 0;
}
SYS_INIT(status_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
