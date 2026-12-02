/*
 * Wi-Fi -> USB print server for a USB-only printer.
 *
 * The computer renders the job with its own driver and sends the raw
 * printer data over TCP port 9100 (JetDirect / AppSocket). This firmware
 * forwards those bytes, unchanged, to the printer on the native USB port.
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "wifi.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "mdns.h"
#include "usb_printer.h"
#include "raw_server.h"
#include "log_buffer.h"
#include "status_led.h"
#include "web.h"

static const char *TAG = "main";

/* --- printer model in mDNS --------------------------------------------- */

#define NVS_NS     "printer"
#define NVS_KEY_ID "id"

static bool s_mdns_up;

/* Last printer model, kept in NVS so the Bonjour name stays the same while
 * the printer is switched off or after a reboot. */
static bool id_load(usb_printer_id_t *id)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = sizeof(*id);
    esp_err_t err = nvs_get_blob(h, NVS_KEY_ID, id, &len);
    nvs_close(h);
    return err == ESP_OK && len == sizeof(*id);
}

static void id_save(const usb_printer_id_t *id)
{
    usb_printer_id_t old;
    if (id_load(&old) && memcmp(&old, id, sizeof(old)) == 0) {
        return; /* unchanged: spare the flash */
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, NVS_KEY_ID, id, sizeof(*id));
        nvs_commit(h);
        nvs_close(h);
    }
}

/* "Canon MG2500 series": DES if the printer has it, else MFG + MDL, without
 * repeating the maker when MDL already starts with it. */
static void model_name(const usb_printer_id_t *id, char *out, size_t len)
{
    if (id->des[0]) {
        strlcpy(out, id->des, len);
    } else if (id->mfg[0] && strncasecmp(id->mdl, id->mfg, strlen(id->mfg)) != 0) {
        snprintf(out, len, "%s %s", id->mfg, id->mdl);
    } else if (id->mdl[0]) {
        strlcpy(out, id->mdl, len);
    } else {
        strlcpy(out, "USB printer", len);
    }
}

static void mdns_publish(const usb_printer_id_t *id)
{
    char model[96];
    model_name(id, model, sizeof(model));

    /* DNS-SD instance names are limited to 63 bytes. */
    char instance[64];
    snprintf(instance, sizeof(instance), "%.54s (Wi-Fi)", model);

    char product[100];
    snprintf(product, sizeof(product), "(%s)", id->mdl[0] ? id->mdl : model);

    /* These keys are what macOS uses to suggest a driver for a
     * _pdl-datastream ("HP JetDirect - Socket") printer. */
    mdns_txt_item_t txt[8];
    size_t n = 0;
    txt[n++] = (mdns_txt_item_t){"txtvers", "1"};
    txt[n++] = (mdns_txt_item_t){"qtotal", "1"};
    txt[n++] = (mdns_txt_item_t){"ty", model};
    txt[n++] = (mdns_txt_item_t){"product", product};
    if (id->mfg[0]) {
        txt[n++] = (mdns_txt_item_t){"usb_MFG", id->mfg};
    }
    if (id->mdl[0]) {
        txt[n++] = (mdns_txt_item_t){"usb_MDL", id->mdl};
    }
    if (id->cmd[0]) {
        txt[n++] = (mdns_txt_item_t){"usb_CMD", id->cmd};
    }
    txt[n++] = (mdns_txt_item_t){"note", "ESP32-S3 USB print server"};

    if (!s_mdns_up) {
        ESP_ERROR_CHECK(mdns_instance_name_set(instance));
        ESP_ERROR_CHECK(mdns_service_add(instance, "_pdl-datastream", "_tcp", CONFIG_PS_RAW_PORT, txt, n));
        s_mdns_up = true;
    } else {
        mdns_instance_name_set(instance);
        mdns_service_instance_name_set("_pdl-datastream", "_tcp", instance);
        mdns_service_txt_set("_pdl-datastream", "_tcp", txt, n);
    }
    ESP_LOGI(TAG, "Bonjour: \"%s\"", instance);
}

/* Runs in the USB client task when a printer becomes ready. */
static void on_printer_id(const usb_printer_id_t *id)
{
    id_save(id);
    if (s_mdns_up) {
        mdns_publish(id);
    }
}

static void mdns_start(void)
{
    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set(CONFIG_PS_HOSTNAME));

    usb_printer_id_t id = {0};
    if (!id_load(&id)) {
        memset(&id, 0, sizeof(id)); /* nothing seen yet: generic name */
    }
    mdns_publish(&id);
}

/* --- OTA rollback ------------------------------------------------------- */

#define OTA_CONFIRM_TIMEOUT_S 300

/* A freshly OTA-updated image is only kept if it gets back onto the network:
 * otherwise nobody could ever update it again without a cable. With rollback
 * enabled in the bootloader, restarting an unconfirmed image boots the
 * previous one. */
static void ota_confirm_task(void *arg)
{
    for (int s = 0; s < OTA_CONFIRM_TIMEOUT_S; s++) {
        if (wifi_sta_has_ip()) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "new firmware is on the network: keeping it");
            vTaskDelete(NULL);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGE(TAG, "new firmware got no network in %d s: rolling back", OTA_CONFIRM_TIMEOUT_S);
    esp_ota_mark_app_invalid_rollback_and_reboot();
    esp_restart(); /* rollback not available: at least try again */
}

static void confirm_ota_image(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        xTaskCreate(ota_confirm_task, "ota_confirm", 3072, NULL, 3, NULL);
    } else {
        esp_ota_mark_app_valid_cancel_rollback(); /* no-op unless rollback is on */
    }
}

void app_main(void)
{
    log_buffer_init(32 * 1024);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(wifi_start());
    mdns_start();
    ESP_ERROR_CHECK(web_start());

    usb_printer_set_id_callback(on_printer_id);
    ESP_ERROR_CHECK(usb_printer_start(CONFIG_PS_BUFFER_KB * 1024));
    ESP_ERROR_CHECK(raw_server_start(CONFIG_PS_RAW_PORT));
    status_led_start();

    confirm_ota_image();
}
