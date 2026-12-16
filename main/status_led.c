/*
 * Simple status LED driver with esp_timer callback.
 * Patterns are generated in software (no LEDC needed) — sufficient
 * for 1-5 Hz blink on the Shelly Add-on LED.
 *
 * Thread safety: set/blip can be called from any task;
 * the esp_timer callback always runs on the same timer task.
 */

#include "status_led.h"
#include "app_config.h"
#include "hw_config.h"
#include "relay.h"

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static const char *TAG = "status_led";

static bool s_enabled = false;
static int  s_pin = -1;
static bool s_active_high = true;

/* WS2812 ring (Plug US Gen4): every LED shows the same colour as one status LED.
 * With per-relay groups (Power Strip 4 Gen4, 3 LEDs per outlet) the blinking
 * patterns use the whole ring, and the steady ones (off, on, heartbeat) show
 * each relay on its own group. */
#define RING_MAX_LEDS  16
#define RING_RES_HZ    10000000
static int                  s_ring_n = 0;
static rmt_channel_handle_t s_ring_chan;
static rmt_encoder_handle_t s_ring_enc;
static const uint8_t        RING_ON_GRB[3] = { 0x30, 0x30, 0x30 };   /* dim white */
static int                  s_ring_group = 0;

static status_led_pattern_t s_pattern = STATUS_LED_OFF;
static portMUX_TYPE         s_pattern_mux = portMUX_INITIALIZER_UNLOCKED;

static esp_timer_handle_t   s_timer = NULL;
static bool                 s_phase = false;       /* current on/off phase */
static int64_t              s_blip_end_us = 0;     /* pulse deadline (0 = inactive) */

static inline void led_set_raw(bool on)
{
    if (!s_enabled) return;
    if (s_ring_n > 0) {
        /* rmt_transmit reads px until the frame is out, so it must outlive
         * this call and must not change while a frame is still sending. */
        static uint8_t px[RING_MAX_LEDS * 3];
        rmt_tx_wait_all_done(s_ring_chan, 10);
        bool per_relay = s_ring_group > 0 &&
            (s_pattern == STATUS_LED_OFF || s_pattern == STATUS_LED_ON ||
             s_pattern == STATUS_LED_HEARTBEAT);
        for (int i = 0; i < s_ring_n; i++) {
            bool lit = per_relay ? relay_get_ch(i / s_ring_group) : on;
            if (lit) memcpy(&px[i * 3], RING_ON_GRB, 3);
            else     memset(&px[i * 3], 0, 3);
        }
        const rmt_transmit_config_t tx = { .loop_count = 0 };
        rmt_transmit(s_ring_chan, s_ring_enc, px, (size_t)s_ring_n * 3, &tx);
        return;
    }
    int level = (on == s_active_high) ? 1 : 0;
    gpio_set_level((gpio_num_t)s_pin, level);
}

static void schedule_next(uint32_t period_us);

static void timer_cb(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();

    /* An active blip keeps the LED on briefly regardless of pattern. */
    if (s_blip_end_us != 0) {
        if (now < s_blip_end_us) {
            led_set_raw(true);
            schedule_next(10 * 1000);  /* check elke 10 ms */
            return;
        }
        s_blip_end_us = 0;
        /* fall through to normal pattern */
    }

    switch (s_pattern) {
    case STATUS_LED_OFF:
        led_set_raw(false);
        return;  /* do not reschedule timer */
    case STATUS_LED_ON:
        led_set_raw(true);
        return;
    case STATUS_LED_SLOW_BLINK:
        s_phase = !s_phase;
        led_set_raw(s_phase);
        schedule_next(500 * 1000);   /* 1 Hz */
        break;
    case STATUS_LED_FAST_BLINK:
        s_phase = !s_phase;
        led_set_raw(s_phase);
        schedule_next(100 * 1000);   /* 5 Hz */
        break;
    case STATUS_LED_HEARTBEAT:
        if (s_phase) {
            led_set_raw(false);
            s_phase = false;
            schedule_next(1950 * 1000);  /* 1.95 s donker */
        } else {
            led_set_raw(true);
            s_phase = true;
            schedule_next(50 * 1000);    /* 50 ms aan */
        }
        break;
    }
}

static void schedule_next(uint32_t period_us)
{
    if (!s_timer) return;
    esp_timer_stop(s_timer);
    esp_timer_start_once(s_timer, period_us);
}

esp_err_t status_led_init(void)
{
    s_pin = hw_profile()->led_gpio;
    s_active_high = hw_profile()->led_active_high;

    if (s_pin < 0) {
        ESP_LOGI(TAG, "Status LED disabled (no LED GPIO, %d)", s_pin);
        return ESP_OK;
    }

    gpio_hold_dis((gpio_num_t)s_pin);   /* stock leaves pad hold on some LED pins */

    int ring_n = hw_profile()->led_ws2812_count;
    if (ring_n > 0) {
        s_ring_n = ring_n > RING_MAX_LEDS ? RING_MAX_LEDS : ring_n;
        s_ring_group = hw_profile()->led_ring_group;
        const rmt_tx_channel_config_t ch = {
            .gpio_num = s_pin,
            .clk_src = RMT_CLK_SRC_DEFAULT,
            .resolution_hz = RING_RES_HZ,
            .mem_block_symbols = 48,
            .trans_queue_depth = 4,
        };
        /* WS2812 timing at 10 MHz: 0 = 0.3/0.9 us, 1 = 0.9/0.3 us, GRB, MSB first.
         * The line idles low between frames, which doubles as the reset code. */
        const rmt_bytes_encoder_config_t enc = {
            .bit0 = { .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9 },
            .bit1 = { .level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3 },
            .flags.msb_first = 1,
        };
        esp_err_t rerr = rmt_new_tx_channel(&ch, &s_ring_chan);
        if (rerr == ESP_OK) rerr = rmt_new_bytes_encoder(&enc, &s_ring_enc);
        if (rerr == ESP_OK) rerr = rmt_enable(s_ring_chan);
        if (rerr != ESP_OK) {
            ESP_LOGE(TAG, "WS2812 ring on GPIO%d failed: %s", s_pin, esp_err_to_name(rerr));
            s_ring_n = 0;
            return rerr;
        }
    }

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << s_pin),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = (s_ring_n > 0) ? ESP_OK : gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config(%d) failed: %s", s_pin, esp_err_to_name(err));
        return err;
    }

    const esp_timer_create_args_t targs = {
        .callback = &timer_cb,
        .name     = "status_led",
    };
    err = esp_timer_create(&targs, &s_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(err));
        return err;
    }

    s_enabled = true;
    led_set_raw(false);
    if (s_ring_n > 0) {
        ESP_LOGI(TAG, "Status LED = %d x WS2812 ring on GPIO%d", s_ring_n, s_pin);
    } else {
        ESP_LOGI(TAG, "Status LED active on GPIO%d (active_%s)",
                 s_pin, s_active_high ? "high" : "low");
    }
    return ESP_OK;
}

void status_led_set(status_led_pattern_t pattern)
{
    if (!s_enabled) return;
    taskENTER_CRITICAL(&s_pattern_mux);
    s_pattern = pattern;
    s_phase = false;
    taskEXIT_CRITICAL(&s_pattern_mux);
    /* Trigger callback immediately so the new pattern takes effect right away. */
    schedule_next(1000);  /* 1 ms */
}

void status_led_replace(status_led_pattern_t from, status_led_pattern_t to)
{
    if (!s_enabled) return;
    bool match;
    taskENTER_CRITICAL(&s_pattern_mux);
    match = (s_pattern == from);
    if (match) {
        s_pattern = to;
        s_phase = false;
    }
    taskEXIT_CRITICAL(&s_pattern_mux);
    if (match) schedule_next(1000);
}

void status_led_blip(void)
{
    if (!s_enabled) return;
    s_blip_end_us = esp_timer_get_time() + 50 * 1000;  /* 50 ms */
    schedule_next(1000);
}

void status_led_refresh(void)
{
    if (!s_enabled || s_ring_group <= 0) return;
    if (s_pattern == STATUS_LED_OFF || s_pattern == STATUS_LED_ON ||
        s_pattern == STATUS_LED_HEARTBEAT)
        schedule_next(1000);
}
