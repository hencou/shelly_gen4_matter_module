/*
 * Button driver for the device inputs. GPIOs and polarity come from the active
 * hardware profile (hw_config.c):
 *   INPUT_SW1..SW4   switch inputs; mains-referenced (active-high, no pull) or
 *                    local buttons to GND (active-low, pull-up: Power Strip,
 *                    or the SW pull-up setting for a 3.3 V bench)
 *   INPUT_DIGITAL    Add-on Digital IN (Add-on models only, pin per model),
 *                    active-low with pull-up
 *   INPUT_BTN        onboard button, active-low with pull-up
 *
 * All inputs have the same behavior (see on_button_event in app_main.cpp):
 *   SHORT_PRESS       -> Matter Toggle + relay tick
 *   DOUBLE_PRESS      -> ColorControl MoveToColorTemperature (2700K)
 *   LONG_PRESS_START  -> dim start (LevelControl MoveWithOnOff — turns on lamp if off)
 *   LONG_PRESS_STOP   -> dim stop (LevelControl Stop)
 *   SHORT_LONG_START  -> color temp adjust (ColorControl MoveColorTemp)
 *   SHORT_LONG_STOP   -> color temp stop (ColorControl StopMoveStep)
 *   6x click          -> MODE_TOGGLE (enable WiFi alongside Thread)
 *
 * Detection:
 *   Single short press has a DOUBLE_CLICK_WINDOW_MS delay to distinguish
 *   from double press. Long press (brightness) fires immediately on hold.
 *   Short-long (color temp) = tap + hold: first tap sets pending_clicks,
 *   second press held > LONG_PRESS_MS triggers SHORT_LONG_START.
 *
 * Driver uses ISR-to-queue with its own FreeRTOS task so that
 * Matter stack calls happen in task context.
 *
 * NOTE on optocoupler debounce:
 *   gpio_get_level() in the ISR sometimes returns the old value for an
 *   optocoupler because the rise time is slower than the ISR latency.
 *   Therefore the level is NOT read in the ISR but in the task, after
 *   a short DEBOUNCE_READ_US delay. This way handle_edge() always reads
 *   the stable final state.
 */

#include "button.h"
#include "app_config.h"
#include "hw_config.h"
#include "settings.h"

#include <string.h>
#include "esp_log.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

static const char *TAG = "button";

/* Wait this duration after an ISR before reading the GPIO level.
 * Optocouplers typically have 1-5 ms rise time; 10 ms is safe. */
#define DEBOUNCE_READ_US    10000   /* 10 ms */

typedef struct {
    input_id_t id;
    int64_t    t_us;    /* timestamp of the ISR */
} btn_isr_msg_t;

#define CLICK_HISTORY 8

typedef struct {
    int     gpio;
    bool    enabled;
    bool    active_low;
    bool    pressed;
    int64_t press_start_us;
    bool    long_fired;
    bool    reset_fired;        /* FACTORY_RESET_HOLD already sent for this hold */
    int64_t click_hist[CLICK_HISTORY];
    uint8_t click_idx;
    /* double-click / short-long detection */
    int64_t pending_short_us;   /* timestamp of last short release (0 = none) */
    uint8_t pending_clicks;     /* number of short presses awaiting dispatch */
    bool    in_combo_long;      /* true when current hold follows a recent tap */
} btn_state_t;

static QueueHandle_t s_evt_q;
static button_cb_t   s_cb;
static btn_state_t   s_state[INPUT_COUNT];

static inline bool level_is_pressed(const btn_state_t *s, int level)
{
    return s->active_low ? (level == 0) : (level == 1);
}

static void IRAM_ATTR btn_isr(void *arg)
{
    input_id_t id = (input_id_t)(uintptr_t)arg;
    btn_isr_msg_t msg = {
        .id   = id,
        .t_us = esp_timer_get_time(),
    };
    BaseType_t hpw = pdFALSE;
    xQueueSendFromISR(s_evt_q, &msg, &hpw);
    if (hpw) portYIELD_FROM_ISR();
}

static void handle_edge(btn_isr_msg_t *m)
{
    btn_state_t *s = &s_state[m->id];
    if (!s->enabled) return;

    /* Wait until the pin is stable (optocoupler rise time / debounce) */
    int64_t now = esp_timer_get_time();
    int64_t elapsed = now - m->t_us;
    if (elapsed < DEBOUNCE_READ_US) {
        vTaskDelay(pdMS_TO_TICKS((DEBOUNCE_READ_US - elapsed) / 1000 + 1));
    }

    /* Read level now that the pin is stable */
    int level = gpio_get_level(s->gpio);
    bool pressed_now = level_is_pressed(s, level);

    ESP_LOGD(TAG, "edge id=%d level=%d pressed_now=%d was_pressed=%d",
             m->id, level, pressed_now, s->pressed);

    if (pressed_now && !s->pressed) {
        /* rising edge: button pressed */
        s->pressed        = true;
        s->press_start_us = m->t_us;
        s->long_fired     = false;
        s->reset_fired    = false;
        /* If there are pending clicks (recent short press), this press
         * could become a short-long combo (tap + hold). */
        s->in_combo_long  = (s->pending_clicks > 0);
        if (s_cb) s_cb(m->id, BTN_EVT_CONTACT_CLOSED);

    } else if (!pressed_now && s->pressed) {
        /* falling edge: button released */
        int64_t dur_ms = (m->t_us - s->press_start_us) / 1000;
        s->pressed = false;
        if (s_cb) s_cb(m->id, BTN_EVT_CONTACT_OPEN);

        if (s->long_fired) {
            /* Release after a long hold */
            if (s->in_combo_long) {
                if (s_cb) s_cb(m->id, BTN_EVT_SHORT_LONG_STOP);
            } else {
                if (s_cb) s_cb(m->id, BTN_EVT_LONG_PRESS_STOP);
            }
            s->pending_clicks = 0;
            s->pending_short_us = 0;
            s->in_combo_long = false;

        } else if (dur_ms >= LONG_PRESS_MS) {
            /* edge case: long_fired not yet set but duration >= threshold */
            s->long_fired = true;
            if (s->in_combo_long) {
                if (s_cb) s_cb(m->id, BTN_EVT_SHORT_LONG_START);
                if (s_cb) s_cb(m->id, BTN_EVT_SHORT_LONG_STOP);
            } else {
                if (s_cb) s_cb(m->id, BTN_EVT_LONG_PRESS_START);
                if (s_cb) s_cb(m->id, BTN_EVT_LONG_PRESS_STOP);
            }
            s->pending_clicks = 0;
            s->pending_short_us = 0;
            s->in_combo_long = false;

        } else if (dur_ms > 20) {
            /* short press — check 6x mode toggle first (wider window) */
            s->click_hist[s->click_idx] = m->t_us;
            s->click_idx = (s->click_idx + 1) % CLICK_HISTORY;

            uint8_t cnt = 0;
            for (int i = 0; i < CLICK_HISTORY; i++) {
                int64_t t = s->click_hist[i];
                if (t == 0) continue;
                if ((m->t_us - t) / 1000 <= MODE_TOGGLE_WINDOW_MS) cnt++;
            }

            if (cnt >= MODE_TOGGLE_CLICKS) {
                memset(s->click_hist, 0, sizeof(s->click_hist));
                s->pending_clicks = 0;
                s->pending_short_us = 0;
                if (s_cb) s_cb(m->id, BTN_EVT_MODE_TOGGLE);
            } else {
                /* Defer dispatch — wait for possible double-click or short-long */
                s->pending_clicks++;
                s->pending_short_us = m->t_us;
            }
            s->in_combo_long = false;
        }
    }
    /* otherwise: duplicate ISR on same edge or noise -> ignore */
}

static void check_long_press(int64_t now_us)
{
    for (int i = 0; i < INPUT_COUNT; i++) {
        btn_state_t *s = &s_state[i];
        if (!s->enabled || !s->pressed) continue;
        int64_t dur_ms = (now_us - s->press_start_us) / 1000;
        if (i == (int)button_service_input() && !s->reset_fired &&
            dur_ms >= FACTORY_RESET_HOLD_MS) {
            s->reset_fired = true;
            if (s_cb) s_cb((input_id_t)i, BTN_EVT_FACTORY_RESET_HOLD);
        }
        if (s->long_fired) continue;
        if (dur_ms >= LONG_PRESS_MS) {
            s->long_fired = true;
            if (s->in_combo_long) {
                if (s_cb) s_cb((input_id_t)i, BTN_EVT_SHORT_LONG_START);
            } else {
                if (s_cb) s_cb((input_id_t)i, BTN_EVT_LONG_PRESS_START);
            }
        }
    }
}

static void check_pending(int64_t now_us)
{
    for (int i = 0; i < INPUT_COUNT; i++) {
        btn_state_t *s = &s_state[i];
        if (!s->enabled || s->pending_clicks == 0 || s->pressed) continue;

        int64_t elapsed_ms = (now_us - s->pending_short_us) / 1000;
        if (elapsed_ms < DOUBLE_CLICK_WINDOW_MS) continue;

        uint8_t cnt = s->pending_clicks;
        s->pending_clicks = 0;
        s->pending_short_us = 0;

        if (cnt == 2) {
            if (s_cb) s_cb((input_id_t)i, BTN_EVT_DOUBLE_PRESS);
        } else {
            /* 1 click, or 3-5 clicks (fallback to single toggle) */
            if (s_cb) s_cb((input_id_t)i, BTN_EVT_SHORT_PRESS);
        }
    }
}

static void btn_task(void *arg)
{
    btn_isr_msg_t msg;
    for (;;) {
        if (xQueueReceive(s_evt_q, &msg, pdMS_TO_TICKS(50)) == pdTRUE) {
            handle_edge(&msg);
        }
        int64_t now = esp_timer_get_time();
        check_long_press(now);
        check_pending(now);
    }
}

static void config_input(input_id_t id, int gpio, bool active_low, bool pullup)
{
    btn_state_t *st = &s_state[id];
    st->gpio       = gpio;
    st->enabled    = (gpio >= 0);
    st->active_low = active_low;
    if (!st->enabled) return;
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << gpio),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = pullup ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_ANYEDGE,
    };
    gpio_config(&cfg);
}

const char *input_name(input_id_t id)
{
    static const char *const names[INPUT_COUNT] = {
        "sw1", "sw2", "sw3", "sw4", "digital", "btn",
    };
    return ((int)id >= 0 && id < INPUT_COUNT) ? names[id] : "?";
}

input_id_t button_service_input(void)
{
    return hw_profile()->button_gpio >= 0 ? INPUT_BTN : INPUT_SW1;
}

/* GPIO and polarity of an input from the profile, so queries work before
 * button_driver_init (Lua top-level code runs earlier). */
static int profile_input(input_id_t id, bool *active_low)
{
    const hw_profile_t *hw = hw_profile();
    *active_low = true;
    if ((int)id < 0 || id >= INPUT_COUNT) return -1;
    if (id <= INPUT_SW4) {
        /* Mains-referenced inputs are active-high without a pull; local buttons
         * to GND (profile, or the SW pull-up setting on a 3.3 V bench) are
         * active-low with the internal pull-up. */
        *active_low = hw->switches_active_low || settings_sw_pullup_get();
        return hw->switch_gpio[id - INPUT_SW1];
    }
    if (id == INPUT_DIGITAL) return hw->has_addon ? hw->addon_digital_gpio : -1;
    return hw->button_gpio;
}

int button_input_gpio(input_id_t id)
{
    bool active_low;
    return profile_input(id, &active_low);
}

int button_input_pressed(input_id_t id)
{
    bool active_low;
    int gpio = profile_input(id, &active_low);
    if (gpio < 0) return -1;
    /* Until button_driver_init configures the pin its level means nothing;
     * after that use the polarity it was configured with at boot. */
    if (!s_state[id].enabled) return 0;
    return level_is_pressed(&s_state[id], gpio_get_level(gpio)) ? 1 : 0;
}

void button_inputs_configure(void)
{
    static bool done;
    if (done) return;
    done = true;
    /* Active-low inputs get the internal pull-up. The Add-on Digital IN needs
     * it too: the isolator does not pull up the ESP32 side. */
    for (int i = 0; i < INPUT_COUNT; i++) {
        bool active_low;
        int gpio = profile_input((input_id_t)i, &active_low);
        config_input((input_id_t)i, gpio, active_low, active_low);
    }
}

void button_driver_init(button_cb_t cb)
{
    s_cb = cb;
    button_inputs_configure();
    const bool sw_low = s_state[INPUT_SW1].active_low;

    s_evt_q = xQueueCreate(16, sizeof(btn_isr_msg_t));
    esp_err_t isr_svc_err = gpio_install_isr_service(0);
    if (isr_svc_err != ESP_OK && isr_svc_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(isr_svc_err));
    }

    for (int i = 0; i < INPUT_COUNT; i++) {
        if (!s_state[i].enabled) continue;
        gpio_isr_handler_add(s_state[i].gpio, btn_isr, (void *)(uintptr_t)i);
        ESP_LOGI(TAG, "input %d on GPIO%d (active-%s)", i, s_state[i].gpio,
                 s_state[i].active_low ? "low" : "high");
    }

    BaseType_t btn_r = xTaskCreate(btn_task, "btn_task", 3072, NULL, 10, NULL);
    ESP_LOGI(TAG, "button driver init: SW %s, service input %d, task %s",
             sw_low ? "active-low (pull-up)" : "active-high",
             (int)button_service_input(), btn_r == pdPASS ? "OK" : "FAIL");
}
