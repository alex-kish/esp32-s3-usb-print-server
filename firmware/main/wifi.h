#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi_types.h"

/*
 * Wi-Fi station plus an on-demand setup access point.
 *
 * Credentials come from NVS (saved from the setup page) or, if none were
 * saved, from menuconfig. The setup AP "<hostname>-setup" is WPA2 protected
 * with the OTA password and starts when:
 *   - no network is configured,
 *   - the home network has not been reachable for a few minutes,
 *   - the BOOT button is held for 3 seconds.
 * It stops by itself once the home network is back and nobody uses it.
 */

esp_err_t wifi_start(void);

bool wifi_sta_has_ip(void);
bool wifi_ap_active(void);

/* SSID the station is configured for ("" if none). */
void wifi_get_ssid(char *out, size_t out_len);

/* Start the setup AP now (no-op if already running). */
esp_err_t wifi_ap_start(void);

/* Blocking scan. Returns the number of records written to out. */
int wifi_scan(wifi_ap_record_t *out, int max);

/* Save new credentials to NVS and reconnect to them. */
esp_err_t wifi_set_credentials(const char *ssid, const char *password);

/* True if addr (network byte order) is this board's address on the setup AP. */
bool wifi_is_ap_local_addr(uint32_t addr);
