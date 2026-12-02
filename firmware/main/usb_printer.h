#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/*
 * USB host side: finds a USB Printer class (0x07) device on the native
 * USB port, claims it and streams buffered data to its bulk OUT endpoint.
 */

/* Install the USB host stack and start the worker tasks.
 * buffer_size: job buffer, allocated in PSRAM when available. */
esp_err_t usb_printer_start(size_t buffer_size);

/* True while a printer is attached and its interface is claimed. */
bool usb_printer_is_ready(void);

/* Block until a printer is ready or the timeout expires. */
bool usb_printer_wait_ready(uint32_t timeout_ms);

/* Increments every time a printer is (re)attached. A job compares it to
 * the value it started with to notice that the printer was replugged. */
uint32_t usb_printer_generation(void);

/* Count of failed USB transfers since boot. */
uint32_t usb_printer_error_count(void);

/* Total bytes handed to the printer since boot. */
uint64_t usb_printer_bytes_sent(void);

/* One-line human readable USB state for the status page. */
void usb_printer_status_text(char *out, size_t out_size);

/* Queue data for the printer. Blocks up to timeout_ms while the buffer is
 * full; returns how many bytes were queued (may be less than len). */
size_t usb_printer_write(const void *data, size_t len, uint32_t timeout_ms);

/* True once everything queued so far has been handed to the printer
 * (or dropped because the printer went away). Waits up to timeout_ms. */
bool usb_printer_wait_idle(uint32_t timeout_ms);

/* Identity of the attached printer. Taken from the IEEE 1284 Device ID
 * (Printer class GET_DEVICE_ID request); falls back to the USB string
 * descriptors if the printer does not answer it. */
typedef struct {
    uint16_t vid;
    uint16_t pid;
    char mfg[48];  /* MFG / MANUFACTURER, e.g. "Canon" */
    char mdl[64];  /* MDL / MODEL, e.g. "MG2500 series" */
    char des[96];  /* DES / DESCRIPTION, may be empty */
    char cmd[160]; /* CMD / COMMAND SET (printer languages), may be empty */
} usb_printer_id_t;

/* Called from the USB client task each time a printer becomes ready.
 * Keep it short; it must not call back into this module's write path. */
typedef void (*usb_printer_id_cb_t)(const usb_printer_id_t *id);
void usb_printer_set_id_callback(usb_printer_id_cb_t cb);

/* Identity of the printer seen last since boot. False if none yet. */
bool usb_printer_get_id(usb_printer_id_t *out);
