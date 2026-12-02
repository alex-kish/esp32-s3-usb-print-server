#include "status_led.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "led_strip.h"
#include "raw_server.h"
#include "usb_printer.h"
#include "wifi.h"

static const char *TAG = "led";

#define LED_GPIO        CONFIG_PS_LED_GPIO
#define BRIGHTNESS      24  /* of 255: the LED is very bright up close */

static led_strip_handle_t s_led;

static void led_task(void *arg)
{
    bool blink = false;
    for (;;) {
        uint8_t r = 0, g = 0, b = 0;
        blink = !blink;
        if (raw_server_job_active()) {
            b = blink ? BRIGHTNESS : 0;
        } else if (wifi_ap_active()) {
            r = blink ? BRIGHTNESS : 0;
            b = blink ? BRIGHTNESS : 0;
        } else if (!wifi_sta_has_ip()) {
            r = BRIGHTNESS;
        } else if (usb_printer_is_ready()) {
            g = BRIGHTNESS;
        } else {
            r = BRIGHTNESS;
            g = BRIGHTNESS * 2 / 3;
        }
        led_strip_set_pixel(s_led, 0, r, g, b);
        led_strip_refresh(s_led);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

esp_err_t status_led_start(void)
{
    const led_strip_config_t strip_cfg = {
        .strip_gpio_num = LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    const led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_led);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RGB LED init failed: %s", esp_err_to_name(err));
        return err;
    }
    xTaskCreate(led_task, "status_led", 3072, NULL, 2, NULL);
    return ESP_OK;
}
