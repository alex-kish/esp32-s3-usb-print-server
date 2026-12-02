#include "usb_printer.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/stream_buffer.h"
#include "freertos/idf_additions.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_printer";

#define USB_CLASS_PRINTER   0x07
#define XFER_SIZE           (16 * 1024)
#define EV_READY            BIT0
#define DEVICE_ID_MAX       1024    /* GET_DEVICE_ID data stage, bytes */
#define DEVICE_ID_WAIT_MS   2000

/* --- shared state ------------------------------------------------------ */

static usb_host_client_handle_t s_client;
static EventGroupHandle_t s_events;
static StreamBufferHandle_t s_stream;
static usb_transfer_t *s_xfer;
static SemaphoreHandle_t s_xfer_done;

/* s_lock guards the device fields against the writer task submitting a
 * transfer while the client task is tearing the device down. */
static SemaphoreHandle_t s_lock;
static usb_device_handle_t s_dev;
static uint8_t s_intf;
static uint8_t s_ep_out;
static volatile bool s_dev_gone;
static volatile bool s_in_flight;

/* Written only from inside client_event_cb, i.e. in the client task. */
static uint8_t s_new_dev_addr;

/* Device being set up by open_device(): DEV_GONE for it must not be lost
 * while we wait for the Device ID control transfer. */
static usb_device_handle_t s_opening;
static volatile bool s_opening_gone;

/* Control transfer for GET_DEVICE_ID; busy until its callback runs. */
static usb_transfer_t *s_ctrl;
static volatile bool s_ctrl_busy;

/* Identity of the last printer, guarded by s_id_mux. */
static usb_printer_id_t s_id;
static bool s_id_valid;
static portMUX_TYPE s_id_mux = portMUX_INITIALIZER_UNLOCKED;
static usb_printer_id_cb_t s_id_cb;

static volatile uint32_t s_generation;
static volatile uint32_t s_errors;
static volatile uint64_t s_bytes_sent;

/* Human readable state, shown on the status page. */
static char s_status[160] = "USB host not started";
static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...)
{
    char tmp[sizeof(s_status)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    portENTER_CRITICAL(&s_status_mux);
    memcpy(s_status, tmp, sizeof(s_status));
    portEXIT_CRITICAL(&s_status_mux);
}

/* Bytes accepted by usb_printer_write() vs. bytes finished by the writer
 * (sent or dropped). Equal means idle. Wrap-around is harmless. */
static volatile uint32_t s_bytes_queued;
static volatile uint32_t s_bytes_done;

/* --- helpers ----------------------------------------------------------- */

static void str_desc_to_ascii(const usb_str_desc_t *d, char *out, size_t out_len)
{
    size_t n = 0;
    if (d) {
        size_t chars = (d->bLength - 2) / 2;
        for (size_t i = 0; i < chars && n + 1 < out_len; i++) {
            uint16_t c = d->wData[i];
            out[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
    }
    out[n] = '\0';
}

typedef struct {
    uint8_t intf;
    uint8_t alt;
    uint8_t protocol;
    uint8_t ep_out;
    uint8_t ep_in;
} printer_intf_t;

/* Walk the configuration descriptor and return the first interface of
 * class Printer that has a bulk OUT endpoint. */
static bool find_printer_interface(const usb_config_desc_t *cfg, printer_intf_t *res)
{
    const uint8_t *p = (const uint8_t *)cfg;
    const int total = cfg->wTotalLength;
    printer_intf_t cur = {0};
    bool in_printer = false;

    for (int off = 0; off + 2 <= total;) {
        const uint8_t len = p[off];
        const uint8_t type = p[off + 1];
        if (len < 2 || off + len > total) {
            break;
        }
        if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE && len >= sizeof(usb_intf_desc_t)) {
            if (in_printer && cur.ep_out) {
                break; /* previous interface qualifies */
            }
            const usb_intf_desc_t *d = (const usb_intf_desc_t *)(p + off);
            in_printer = d->bInterfaceClass == USB_CLASS_PRINTER;
            cur = (printer_intf_t){
                .intf = d->bInterfaceNumber,
                .alt = d->bAlternateSetting,
                .protocol = d->bInterfaceProtocol,
            };
        } else if (type == USB_B_DESCRIPTOR_TYPE_ENDPOINT && in_printer && len >= sizeof(usb_ep_desc_t)) {
            const usb_ep_desc_t *e = (const usb_ep_desc_t *)(p + off);
            if ((e->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) == USB_BM_ATTRIBUTES_XFER_BULK) {
                if (e->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
                    cur.ep_in = e->bEndpointAddress;
                } else {
                    cur.ep_out = e->bEndpointAddress;
                }
            }
        }
        off += len;
    }

    if (in_printer && cur.ep_out) {
        *res = cur;
        return true;
    }
    return false;
}

/* --- IEEE 1284 Device ID ---------------------------------------------- */

static void ctrl_cb(usb_transfer_t *t)
{
    s_ctrl_busy = false;
}

/* Copy printable ASCII, collapse runs of spaces, trim both ends. */
static void copy_clean(char *out, size_t out_len, const char *in, size_t in_len)
{
    size_t n = 0;
    for (size_t i = 0; i < in_len && in[i] && n + 1 < out_len; i++) {
        char c = in[i];
        if (c < 0x20 || c > 0x7e) {
            c = ' ';
        }
        if (c == ' ' && (n == 0 || out[n - 1] == ' ')) {
            continue;
        }
        out[n++] = c;
    }
    while (n > 0 && out[n - 1] == ' ') {
        n--;
    }
    out[n] = '\0';
}

/* Find "KEY:value;" in a Device ID string. Keys are matched without regard
 * to case; long and short spellings (MFG / MANUFACTURER) are both tried. */
static void id_field(const char *id, const char *key1, const char *key2, char *out, size_t out_len)
{
    out[0] = '\0';
    const char *p = id;
    while (*p) {
        while (*p == ' ' || *p == ';') {
            p++;
        }
        const char *colon = strchr(p, ':');
        if (!colon) {
            return;
        }
        const char *end = strchr(colon, ';');
        if (!end) {
            end = colon + strlen(colon);
        }
        size_t klen = colon - p;
        if ((strlen(key1) == klen && strncasecmp(p, key1, klen) == 0) ||
            (key2 && strlen(key2) == klen && strncasecmp(p, key2, klen) == 0)) {
            copy_clean(out, out_len, colon + 1, end - colon - 1);
            return;
        }
        p = *end ? end + 1 : end;
    }
}

/* Ask the printer for its IEEE 1284 Device ID. Runs in the client task, so
 * it pumps client events itself while it waits for the transfer. */
static bool read_device_id(usb_device_handle_t dev, uint8_t cfg_index, uint8_t intf, uint8_t alt,
                           char *out, size_t out_len)
{
    if (s_ctrl_busy) {
        return false; /* an earlier request never finished */
    }
    usb_setup_packet_t *setup = (usb_setup_packet_t *)s_ctrl->data_buffer;
    setup->bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN | USB_BM_REQUEST_TYPE_TYPE_CLASS |
                           USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest = 0; /* GET_DEVICE_ID */
    setup->wValue = cfg_index;
    setup->wIndex = (uint16_t)((intf << 8) | alt);
    setup->wLength = DEVICE_ID_MAX;
    s_ctrl->num_bytes = sizeof(usb_setup_packet_t) + DEVICE_ID_MAX;
    s_ctrl->device_handle = dev;
    s_ctrl->bEndpointAddress = 0;
    s_ctrl->callback = ctrl_cb;
    s_ctrl->context = NULL;

    s_ctrl_busy = true;
    esp_err_t err = usb_host_transfer_submit_control(s_client, s_ctrl);
    if (err != ESP_OK) {
        s_ctrl_busy = false;
        ESP_LOGW(TAG, "GET_DEVICE_ID submit failed: %s", esp_err_to_name(err));
        return false;
    }
    const TickType_t start = xTaskGetTickCount();
    while (s_ctrl_busy && xTaskGetTickCount() - start < pdMS_TO_TICKS(DEVICE_ID_WAIT_MS)) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    if (s_ctrl_busy) {
        ESP_LOGW(TAG, "GET_DEVICE_ID: no answer in %d ms", DEVICE_ID_WAIT_MS);
        return false;
    }
    if (s_ctrl->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "GET_DEVICE_ID failed: status %d", s_ctrl->status);
        return false;
    }

    const uint8_t *d = s_ctrl->data_buffer + sizeof(usb_setup_packet_t);
    const int got = s_ctrl->actual_num_bytes - (int)sizeof(usb_setup_packet_t);
    if (got <= 2) {
        return false;
    }
    /* Two-byte length prefix, big-endian per the spec; some printers send
     * it little-endian, so fall back to what we actually received. */
    int len = (d[0] << 8) | d[1];
    if (len < 2 || len > got) {
        len = d[0] | (d[1] << 8);
        if (len < 2 || len > got) {
            len = got;
        }
    }
    size_t n = 0;
    for (int i = 2; i < len && n + 1 < out_len; i++) {
        out[n++] = (d[i] >= 0x20 && d[i] < 0x7f) ? (char)d[i] : ' ';
    }
    out[n] = '\0';
    return n > 0;
}

/* Fill *id from the Device ID string, or from USB strings as a fallback. */
static void build_id(usb_printer_id_t *id, const char *dev_id, const char *manuf, const char *product)
{
    if (dev_id) {
        id_field(dev_id, "MFG", "MANUFACTURER", id->mfg, sizeof(id->mfg));
        id_field(dev_id, "MDL", "MODEL", id->mdl, sizeof(id->mdl));
        id_field(dev_id, "DES", "DESCRIPTION", id->des, sizeof(id->des));
        id_field(dev_id, "CMD", "COMMAND SET", id->cmd, sizeof(id->cmd));
    }
    if (!id->mfg[0]) {
        copy_clean(id->mfg, sizeof(id->mfg), manuf, strlen(manuf));
    }
    if (!id->mdl[0]) {
        copy_clean(id->mdl, sizeof(id->mdl), product, strlen(product));
    }
}

/* --- device lifecycle (client task) ------------------------------------ */

static void open_device(uint8_t addr)
{
    usb_device_handle_t dev;
    esp_err_t err = usb_host_device_open(s_client, addr, &dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "device_open(addr %u) failed: %s", addr, esp_err_to_name(err));
        return;
    }

    const usb_device_desc_t *dd;
    const usb_config_desc_t *cd;
    usb_device_info_t info;
    ESP_ERROR_CHECK(usb_host_get_device_descriptor(dev, &dd));
    ESP_ERROR_CHECK(usb_host_get_active_config_descriptor(dev, &cd));
    ESP_ERROR_CHECK(usb_host_device_info(dev, &info));

    char manuf[48], product[48];
    str_desc_to_ascii(info.str_desc_manufacturer, manuf, sizeof(manuf));
    str_desc_to_ascii(info.str_desc_product, product, sizeof(product));
    ESP_LOGI(TAG, "USB device %04x:%04x \"%s %s\" (%s speed)",
             dd->idVendor, dd->idProduct, manuf, product,
             info.speed == USB_SPEED_FULL ? "full" : "low");

    /* Dump every interface: useful to see what a composite device offers. */
    {
        const uint8_t *p = (const uint8_t *)cd;
        for (int off = 0; off + 2 <= cd->wTotalLength && p[off] >= 2; off += p[off]) {
            if (p[off + 1] == USB_B_DESCRIPTOR_TYPE_INTERFACE && p[off] >= sizeof(usb_intf_desc_t)) {
                const usb_intf_desc_t *d = (const usb_intf_desc_t *)(p + off);
                ESP_LOGI(TAG, "  interface %u alt %u: class 0x%02x sub 0x%02x proto 0x%02x, %u endpoints",
                         d->bInterfaceNumber, d->bAlternateSetting, d->bInterfaceClass,
                         d->bInterfaceSubClass, d->bInterfaceProtocol, d->bNumEndpoints);
            }
        }
    }

    printer_intf_t pi;
    if (!find_printer_interface(cd, &pi)) {
        ESP_LOGW(TAG, "not a printer (no class 0x07 interface with bulk OUT), ignoring");
        set_status("device %04x:%04x \"%s %s\" is not a printer", dd->idVendor, dd->idProduct, manuf, product);
        usb_host_device_close(s_client, dev);
        return;
    }

    /* Who is this? Ask before claiming, while nothing else is going on. */
    usb_printer_id_t id = { .vid = dd->idVendor, .pid = dd->idProduct };
    char *dev_id = malloc(DEVICE_ID_MAX);
    s_opening = dev;
    s_opening_gone = false;
    const bool have_id = dev_id && read_device_id(dev, cd->bConfigurationValue - 1, pi.intf, pi.alt,
                                                  dev_id, DEVICE_ID_MAX);
    s_opening = NULL;
    if (have_id) {
        ESP_LOGI(TAG, "IEEE 1284 Device ID: %s", dev_id);
    } else {
        ESP_LOGW(TAG, "no IEEE 1284 Device ID, using USB strings for the model name");
    }
    build_id(&id, have_id ? dev_id : NULL, manuf, product);
    free(dev_id);
    if (s_opening_gone) {
        ESP_LOGW(TAG, "printer went away during setup");
        set_status("printer disconnected, waiting for a USB device");
        usb_host_device_close(s_client, dev);
        return;
    }
    ESP_LOGI(TAG, "model: MFG \"%s\", MDL \"%s\", DES \"%s\", CMD \"%s\"",
             id.mfg, id.mdl, id.des, id.cmd);

    err = usb_host_interface_claim(s_client, dev, pi.intf, pi.alt);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "interface_claim(%u) failed: %s", pi.intf, esp_err_to_name(err));
        set_status("printer %04x:%04x found, but claiming interface %u failed: %s",
                   dd->idVendor, dd->idProduct, pi.intf, esp_err_to_name(err));
        usb_host_device_close(s_client, dev);
        return;
    }
    set_status("printer ready: %04x:%04x \"%s %s\", interface %u, bulk OUT 0x%02x",
               dd->idVendor, dd->idProduct, manuf, product, pi.intf, pi.ep_out);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_dev = dev;
    s_intf = pi.intf;
    s_ep_out = pi.ep_out;
    s_dev_gone = false;
    s_generation++;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "printer ready: interface %u alt %u protocol %u, bulk OUT 0x%02x, bulk IN 0x%02x",
             pi.intf, pi.alt, pi.protocol, pi.ep_out, pi.ep_in);
    xEventGroupSetBits(s_events, EV_READY);

    portENTER_CRITICAL(&s_id_mux);
    s_id = id;
    s_id_valid = true;
    portEXIT_CRITICAL(&s_id_mux);
    if (s_id_cb) {
        s_id_cb(&id);
    }
}

/* Called in the client task loop after a DEV_GONE event. Closes the device
 * once no transfer is in flight; returns false if it must try again. */
static bool try_close_device(void)
{
    bool closed = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_in_flight) {
        usb_host_interface_release(s_client, s_dev, s_intf);
        usb_host_device_close(s_client, s_dev);
        s_dev = NULL;
        s_dev_gone = false;
        closed = true;
    }
    xSemaphoreGive(s_lock);
    if (closed) {
        ESP_LOGW(TAG, "printer disconnected");
        set_status("printer disconnected, waiting for a USB device");
    }
    return closed;
}

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    switch (msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        ESP_LOGI(TAG, "new USB device enumerated, address %u", msg->new_dev.address);
        if (s_dev == NULL) {
            s_new_dev_addr = msg->new_dev.address;
        }
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        if (s_dev != NULL && msg->dev_gone.dev_hdl == s_dev) {
            xEventGroupClearBits(s_events, EV_READY);
            s_dev_gone = true;
        } else if (s_opening != NULL && msg->dev_gone.dev_hdl == s_opening) {
            s_opening_gone = true;
        }
        break;
    default:
        break;
    }
}

static void client_task(void *arg)
{
    const usb_host_client_config_t cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&cfg, &s_client));

    for (;;) {
        /* Short timeout so a pending close gets retried promptly. */
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(100));

        if (s_new_dev_addr) {
            uint8_t addr = s_new_dev_addr;
            s_new_dev_addr = 0;
            open_device(addr);
        }
        if (s_dev_gone) {
            try_close_device();
        }
    }
}

static void usb_lib_task(void *arg)
{
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

/* --- data path (writer task) ------------------------------------------- */

static void xfer_cb(usb_transfer_t *t)
{
    /* Runs inside usb_host_client_handle_events(), i.e. in client_task. */
    s_in_flight = false;
    xSemaphoreGive(s_xfer_done);
}

static void writer_task(void *arg)
{
    uint8_t *buf = s_xfer->data_buffer;

    for (;;) {
        size_t n = xStreamBufferReceive(s_stream, buf, XFER_SIZE, portMAX_DELAY);
        if (n == 0) {
            continue;
        }

        bool submitted = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_dev != NULL && !s_dev_gone) {
            s_xfer->device_handle = s_dev;
            s_xfer->bEndpointAddress = s_ep_out;
            s_xfer->num_bytes = n;
            s_xfer->callback = xfer_cb;
            s_xfer->context = NULL;
            s_in_flight = true;
            esp_err_t err = usb_host_transfer_submit(s_xfer);
            if (err == ESP_OK) {
                submitted = true;
            } else {
                s_in_flight = false;
                s_errors++;
                ESP_LOGE(TAG, "transfer_submit failed: %s", esp_err_to_name(err));
            }
        }
        xSemaphoreGive(s_lock);

        if (submitted) {
            /* A transfer always completes: on unplug it comes back with
             * NO_DEVICE / CANCELED. If the printer is out of paper it just
             * NAKs and we wait here, which is the back-pressure we want. */
            xSemaphoreTake(s_xfer_done, portMAX_DELAY);
            if (s_xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
                s_errors++;
                ESP_LOGE(TAG, "bulk OUT failed: status %d, %d/%u bytes",
                         s_xfer->status, s_xfer->actual_num_bytes, (unsigned)n);
            }
            s_bytes_sent += s_xfer->actual_num_bytes;
        }
        /* Not submitted = no printer: the data is dropped. The job owner
         * notices via usb_printer_is_ready()/generation and aborts. */
        s_bytes_done += n;
    }
}

/* --- public API -------------------------------------------------------- */

esp_err_t usb_printer_start(size_t buffer_size)
{
    s_events = xEventGroupCreate();
    s_lock = xSemaphoreCreateMutex();
    s_xfer_done = xSemaphoreCreateBinary();
    if (!s_events || !s_lock || !s_xfer_done) {
        return ESP_ERR_NO_MEM;
    }

    s_stream = xStreamBufferCreateWithCaps(buffer_size, 1, MALLOC_CAP_SPIRAM);
    if (s_stream == NULL) {
        ESP_LOGW(TAG, "no PSRAM for a %u KB buffer, using 64 KB of internal RAM",
                 (unsigned)(buffer_size / 1024));
        buffer_size = 64 * 1024;
        s_stream = xStreamBufferCreateWithCaps(buffer_size, 1, MALLOC_CAP_INTERNAL);
        if (s_stream == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "job buffer: %u KB", (unsigned)(buffer_size / 1024));

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install");
    ESP_RETURN_ON_ERROR(usb_host_transfer_alloc(XFER_SIZE, 0, &s_xfer), TAG, "transfer_alloc");
    ESP_RETURN_ON_ERROR(usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + DEVICE_ID_MAX, 0, &s_ctrl),
                        TAG, "ctrl transfer_alloc");

    xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL, 0);
    xTaskCreatePinnedToCore(client_task, "usb_client", 6144, NULL, 9, NULL, 0);
    xTaskCreatePinnedToCore(writer_task, "usb_writer", 4096, NULL, 8, NULL, 1);

    ESP_LOGI(TAG, "USB host started, waiting for a printer on the native USB port");
    set_status("no USB device detected (check VBUS 5V, cable, printer power)");
    return ESP_OK;
}

uint64_t usb_printer_bytes_sent(void)
{
    return s_bytes_sent;
}

void usb_printer_status_text(char *out, size_t out_size)
{
    portENTER_CRITICAL(&s_status_mux);
    strlcpy(out, s_status, out_size);
    portEXIT_CRITICAL(&s_status_mux);
}

bool usb_printer_is_ready(void)
{
    return (xEventGroupGetBits(s_events) & EV_READY) != 0;
}

bool usb_printer_wait_ready(uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_events, EV_READY, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & EV_READY) != 0;
}

uint32_t usb_printer_generation(void)
{
    return s_generation;
}

uint32_t usb_printer_error_count(void)
{
    return s_errors;
}

size_t usb_printer_write(const void *data, size_t len, uint32_t timeout_ms)
{
    size_t sent = xStreamBufferSend(s_stream, data, len, pdMS_TO_TICKS(timeout_ms));
    s_bytes_queued += sent;
    return sent;
}

bool usb_printer_wait_idle(uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while (s_bytes_done != s_bytes_queued) {
        if (xTaskGetTickCount() - start >= limit) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

void usb_printer_set_id_callback(usb_printer_id_cb_t cb)
{
    s_id_cb = cb;
}

bool usb_printer_get_id(usb_printer_id_t *out)
{
    portENTER_CRITICAL(&s_id_mux);
    const bool valid = s_id_valid;
    if (valid) {
        *out = s_id;
    }
    portEXIT_CRITICAL(&s_id_mux);
    return valid;
}
