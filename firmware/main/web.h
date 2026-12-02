#pragma once

#include "esp_err.h"

/* HTTP server on port 80:
 *   GET  /        status + recent log (plain text)
 *   POST /ota     upload a new firmware .bin, then reboot
 *   POST /reboot  restart the board */
esp_err_t web_start(void);
