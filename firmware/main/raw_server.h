#pragma once

#include <stdint.h>
#include "esp_err.h"

/* RAW / JetDirect (AppSocket) server: one job per TCP connection, bytes
 * are passed to the printer unchanged. */
esp_err_t raw_server_start(uint16_t port);

#include <stdbool.h>

/* True while a job connection is open. */
bool raw_server_job_active(void);

/* Jobs finished (ok, failed) since boot. */
void raw_server_job_counts(uint32_t *ok, uint32_t *failed);
