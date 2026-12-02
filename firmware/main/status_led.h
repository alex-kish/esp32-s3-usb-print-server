#pragma once

#include "esp_err.h"

/* Onboard WS2812 RGB LED (GPIO48) shows the state:
 *   red     - no Wi-Fi
 *   yellow  - Wi-Fi up, no printer on USB
 *   green   - printer ready
 *   blue    - printing (blinks)
 *   magenta - setup access point is on (blinks) */
esp_err_t status_led_start(void);
