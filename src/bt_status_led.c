/*
 * Bluetooth status on a single RGB (WS2812) LED.
 *
 * The LED blinks N times, where N is the active Bluetooth device (1-5):
 *   blue   = connected to that device
 *   yellow = pairing (device slot is empty, waiting for a computer to pair);
 *            repeats every few seconds until something connects or it times out
 *   red    = that device is paired but not connected (out of range / asleep)
 *   cyan   = one long blink when typing goes over USB instead of Bluetooth
 *
 * It shows at power-on, whenever the device or its connection changes, and on
 * demand via the &bt_led key. The rest of the time the LED is powered off.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/endpoints.h>
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/endpoint_changed.h>

#include <bt_status_led.h>

LOG_MODULE_REGISTER(bt_status_led, CONFIG_ZMK_LOG_LEVEL);

#if !DT_HAS_CHOSEN(zmk_underglow)
#error "bt_status_led needs a zmk,underglow chosen LED strip"
#endif

#define STRIP_NODE DT_CHOSEN(zmk_underglow)
#define NUM_PIXELS DT_PROP(STRIP_NODE, chain_length)

/* On the nice!nano the LED's power goes through a switch (EXT_POWER). An unlit
 * WS2812 still draws ~1mA, so we cut its power whenever it is not blinking. */
#define HAS_EXT_POWER                                                                              \
    (IS_ENABLED(CONFIG_ZMK_EXT_POWER) && DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic))

#if HAS_EXT_POWER
#include <drivers/ext_power.h>
static const struct device *const ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

static const struct device *const strip = DEVICE_DT_GET(STRIP_NODE);
static struct led_rgb pixels[NUM_PIXELS];

#define B CONFIG_BT_STATUS_LED_BRIGHTNESS
static const struct led_rgb COLOR_OFF = {.r = 0, .g = 0, .b = 0};
static const struct led_rgb COLOR_CONNECTED = {.r = 0, .g = 0, .b = B};
static const struct led_rgb COLOR_PAIRING = {.r = B, .g = B * 3 / 4, .b = 0};
static const struct led_rgb COLOR_DISCONNECTED = {.r = B, .g = 0, .b = 0};
static const struct led_rgb COLOR_USB = {.r = 0, .g = B, .b = B};

enum status {
    STATUS_NONE,
    STATUS_USB,
    STATUS_CONNECTED,
    STATUS_PAIRING,
    STATUS_DISCONNECTED,
};

struct snapshot {
    enum status status;
    uint8_t profile; /* 0-based Bluetooth profile index */
};

static K_SEM_DEFINE(update_sem, 0, 1);
static atomic_t force_show;

static struct snapshot read_snapshot(void) {
#if IS_ENABLED(CONFIG_ZMK_USB)
    if (zmk_endpoint_get_selected().transport == ZMK_TRANSPORT_USB) {
        return (struct snapshot){.status = STATUS_USB};
    }
#endif
#if IS_ENABLED(CONFIG_ZMK_BLE)
    struct snapshot s = {.profile = zmk_ble_active_profile_index()};
    if (zmk_ble_active_profile_is_connected()) {
        s.status = STATUS_CONNECTED;
    } else if (zmk_ble_active_profile_is_open()) {
        s.status = STATUS_PAIRING;
    } else {
        s.status = STATUS_DISCONNECTED;
    }
    return s;
#else
    return (struct snapshot){.status = STATUS_NONE};
#endif
}

static void set_all(struct led_rgb color) {
    for (int i = 0; i < NUM_PIXELS; i++) {
        pixels[i] = color;
    }
    int err = led_strip_update_rgb(strip, pixels, NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("Failed to update LED (%d)", err);
    }
}

static void power_on(void) {
#if HAS_EXT_POWER
    if (device_is_ready(ext_power)) {
        ext_power_enable(ext_power);
        k_msleep(20); /* let the LED wake up before sending it data */
    }
#endif
}

static void power_off(void) {
    set_all(COLOR_OFF);
#if HAS_EXT_POWER
    if (device_is_ready(ext_power)) {
        ext_power_disable(ext_power);
    }
#endif
}

static void blink(struct led_rgb color, int count, int on_ms) {
    power_on();
    for (int i = 0; i < count; i++) {
        set_all(color);
        k_msleep(on_ms);
        set_all(COLOR_OFF);
        k_msleep(CONFIG_BT_STATUS_LED_BLINK_OFF_MS);
    }
    power_off();
}

static void show(struct snapshot s) {
    int count = s.profile + 1;

    switch (s.status) {
    case STATUS_USB:
        LOG_INF("Status: USB");
        blink(COLOR_USB, 1, 3 * CONFIG_BT_STATUS_LED_BLINK_ON_MS);
        break;
    case STATUS_CONNECTED:
        LOG_INF("Status: device %d connected", count);
        blink(COLOR_CONNECTED, count, CONFIG_BT_STATUS_LED_BLINK_ON_MS);
        break;
    case STATUS_PAIRING:
        LOG_INF("Status: device %d pairing", count);
        blink(COLOR_PAIRING, count, CONFIG_BT_STATUS_LED_BLINK_ON_MS);
        break;
    case STATUS_DISCONNECTED:
        LOG_INF("Status: device %d not connected", count);
        blink(COLOR_DISCONNECTED, count, CONFIG_BT_STATUS_LED_BLINK_ON_MS);
        break;
    default:
        break;
    }
}

void bt_status_led_show(void) {
    atomic_set(&force_show, 1);
    k_sem_give(&update_sem);
}

static void bt_status_led_thread(void *p1, void *p2, void *p3) {
    if (!device_is_ready(strip)) {
        LOG_ERR("LED strip device is not ready");
        return;
    }

    k_msleep(CONFIG_BT_STATUS_LED_BOOT_DELAY_MS);
    bt_status_led_show();

    struct snapshot last = {.status = STATUS_NONE};
    int64_t pairing_started = 0;
    k_timeout_t wait = K_FOREVER;

    for (;;) {
        bool woke = k_sem_take(&update_sem, wait) == 0;
        if (woke) {
            /* Switching devices fires several events in a row; let them settle. */
            k_msleep(CONFIG_BT_STATUS_LED_DEBOUNCE_MS);
            k_sem_reset(&update_sem);
        }

        struct snapshot now = read_snapshot();
        bool forced = atomic_clear(&force_show);
        bool changed = now.status != last.status || now.profile != last.profile;

        if (now.status == STATUS_PAIRING && (changed || forced)) {
            pairing_started = k_uptime_get();
        }

        /* Timed out while pairing: repeat the yellow blinks. */
        bool repeat = !woke && now.status == STATUS_PAIRING;

        if (forced || changed || repeat) {
            show(now);
        }
        last = now;

        if (now.status == STATUS_PAIRING &&
            k_uptime_get() - pairing_started < CONFIG_BT_STATUS_LED_PAIRING_TIMEOUT_S * 1000LL) {
            wait = K_MSEC(CONFIG_BT_STATUS_LED_PAIRING_REPEAT_MS);
        } else {
            wait = K_FOREVER;
        }
    }
}

K_THREAD_DEFINE(bt_status_led_tid, 1024, bt_status_led_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

static int bt_status_led_listener(const zmk_event_t *eh) {
    k_sem_give(&update_sem);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(bt_status_led, bt_status_led_listener);
#if IS_ENABLED(CONFIG_ZMK_BLE)
ZMK_SUBSCRIPTION(bt_status_led, zmk_ble_active_profile_changed);
#endif
#if IS_ENABLED(CONFIG_ZMK_USB) || IS_ENABLED(CONFIG_ZMK_BLE)
ZMK_SUBSCRIPTION(bt_status_led, zmk_endpoint_changed);
#endif
