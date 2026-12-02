#include "wifi.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"

static const char *TAG = "wifi";

#define NVS_NS              "wifi"
#define BOOT_GPIO           GPIO_NUM_0
#define BOOT_HOLD_MS        3000
#define LOST_BEFORE_AP_S    180     /* home network gone this long -> setup AP */
#define AP_MIN_UP_S         600     /* keep the AP at least this long */
#define AP_IDLE_STOP_S      120     /* then stop it after this long unused */

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static esp_timer_handle_t s_reconnect_timer;
static SemaphoreHandle_t s_lock;            /* mode changes, scan, credentials */

static char s_ssid[33];
static char s_pass[65];
static volatile bool s_has_ip;
static volatile bool s_ap_on;
static volatile bool s_scanning;
static volatile bool s_expect_disconnect;   /* we disconnected on purpose */
static bool s_ap_unavailable;               /* OTA password unusable as AP key */
static volatile int64_t s_ip_lost_at;       /* us; time the station lost (or never had) an IP */
static int64_t s_ap_started_at;
static volatile int64_t s_ap_last_used_at;

/* --- credentials --------------------------------------------------------- */

static void creds_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t ls = sizeof(s_ssid), lp = sizeof(s_pass);
        if (nvs_get_str(h, "ssid", s_ssid, &ls) == ESP_OK) {
            if (nvs_get_str(h, "pass", s_pass, &lp) != ESP_OK) {
                s_pass[0] = '\0';
            }
            nvs_close(h);
            ESP_LOGI(TAG, "network \"%s\" (saved from the setup page)", s_ssid);
            return;
        }
        nvs_close(h);
    }
    strlcpy(s_ssid, CONFIG_PS_WIFI_SSID, sizeof(s_ssid));
    strlcpy(s_pass, CONFIG_PS_WIFI_PASSWORD, sizeof(s_pass));
    if (s_ssid[0]) {
        ESP_LOGI(TAG, "network \"%s\" (from menuconfig)", s_ssid);
    } else {
        ESP_LOGW(TAG, "no Wi-Fi network configured");
    }
}

static esp_err_t creds_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", pass);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void sta_apply_config(void)
{
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, s_ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, s_pass, sizeof(cfg.sta.password));
    cfg.sta.pmf_cfg.capable = true;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
}

/* --- station ------------------------------------------------------------- */

static void reconnect_cb(void *arg)
{
    if (s_ssid[0] && !s_scanning && !s_has_ip) {
        esp_wifi_connect();
    }
}

static void schedule_reconnect(void)
{
    /* While the setup AP is up, retry rarely: every connect attempt scans
     * all channels and briefly takes the AP off the air. */
    const uint64_t delay_ms = s_ap_on ? 15000 : 1000;
    esp_timer_stop(s_reconnect_timer);
    esp_timer_start_once(s_reconnect_timer, delay_ms * 1000);
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            if (s_ssid[0]) {
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *ev = data;
            if (s_has_ip) {
                s_has_ip = false;
                s_ip_lost_at = esp_timer_get_time();
            }
            if (s_expect_disconnect) {
                s_expect_disconnect = false; /* our own disconnect; the caller reconnects */
            } else if (!s_scanning && s_ssid[0]) {
                ESP_LOGW(TAG, "disconnected from \"%s\" (reason %d), retrying", s_ssid, ev->reason);
                schedule_reconnect();
            }
            break;
        }
        case WIFI_EVENT_AP_STACONNECTED:
            s_ap_last_used_at = esp_timer_get_time();
            ESP_LOGI(TAG, "setup AP: a device connected");
            break;
        case WIFI_EVENT_AP_STADISCONNECTED:
            s_ap_last_used_at = esp_timer_get_time();
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        s_has_ip = true;
        s_expect_disconnect = false; /* never let a stale flag swallow a real disconnect */
        ESP_LOGI(TAG, "connected to \"%s\", IP " IPSTR " (%s.local), RAW port %d",
                 s_ssid, IP2STR(&ev->ip_info.ip), CONFIG_PS_HOSTNAME, CONFIG_PS_RAW_PORT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        if (s_has_ip) {
            s_has_ip = false;
            s_ip_lost_at = esp_timer_get_time();
        }
    }
}

/* --- setup access point -------------------------------------------------- */

static const char *ap_password(void)
{
    return CONFIG_PS_OTA_PASSWORD;
}

esp_err_t wifi_ap_start(void)
{
    const size_t plen = strlen(ap_password());
    if (plen < 8 || plen > 63) {
        if (!s_ap_unavailable) { /* the password is fixed at build time: say it once */
            ESP_LOGE(TAG, "setup AP disabled: it uses the OTA password, which must be 8-63 characters");
            s_ap_unavailable = true;
        }
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (!s_ap_on) {
        wifi_config_t ap = {0};
        snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s-setup", CONFIG_PS_HOSTNAME);
        ap.ap.ssid_len = strlen((char *)ap.ap.ssid);
        strlcpy((char *)ap.ap.password, ap_password(), sizeof(ap.ap.password));
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        ap.ap.channel = 1;
        ap.ap.max_connection = 2;
        ap.ap.pmf_cfg.capable = true;

        err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_AP, &ap);
        }
        if (err == ESP_OK) {
            s_ap_on = true;
            s_ap_started_at = esp_timer_get_time();
            s_ap_last_used_at = s_ap_started_at;
            ESP_LOGW(TAG, "setup AP \"%s\" is up: join it with the OTA password, "
                          "then open http://192.168.4.1/setup", (char *)ap.ap.ssid);
        } else {
            ESP_LOGE(TAG, "setup AP failed: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

static void ap_stop(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ap_on) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        s_ap_on = false;
        ESP_LOGI(TAG, "setup AP stopped (home network is up)");
    }
    xSemaphoreGive(s_lock);
}

static int ap_station_count(void)
{
    wifi_sta_list_t list;
    return esp_wifi_ap_get_sta_list(&list) == ESP_OK ? list.num : 0;
}

/* Watches the BOOT button and decides when the setup AP comes and goes. */
static void supervisor_task(void *arg)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);

    int held_ms = 0;
    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));

        if (gpio_get_level(BOOT_GPIO) == 0) {
            held_ms += 100;
            if (held_ms == BOOT_HOLD_MS) {
                ESP_LOGW(TAG, "BOOT held for %d s", BOOT_HOLD_MS / 1000);
                wifi_ap_start();
            }
        } else {
            held_ms = 0;
        }

        if (++tick % 10) {
            continue; /* the rest once a second */
        }
        const int64_t now = esp_timer_get_time();
        if (!s_ap_on && !s_has_ip && !s_ap_unavailable &&
            (!s_ssid[0] || now - s_ip_lost_at > (int64_t)LOST_BEFORE_AP_S * 1000000)) {
            if (s_ssid[0]) {
                ESP_LOGW(TAG, "no connection to \"%s\" for %d s", s_ssid, LOST_BEFORE_AP_S);
            }
            if (wifi_ap_start() != ESP_OK) {
                s_ip_lost_at = now; /* transient failure: retry after another wait */
            }
        }
        if (s_ap_on) {
            if (ap_station_count() > 0) {
                s_ap_last_used_at = now;
            }
            if (s_has_ip &&
                now - s_ap_started_at > (int64_t)AP_MIN_UP_S * 1000000 &&
                now - s_ap_last_used_at > (int64_t)AP_IDLE_STOP_S * 1000000) {
                ap_stop();
            }
        }
    }
}

/* --- public API ---------------------------------------------------------- */

esp_err_t wifi_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    creds_load();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_netif_set_hostname(s_sta_netif, CONFIG_PS_HOSTNAME));

    const esp_timer_create_args_t targs = {.callback = reconnect_cb, .name = "wifi_reconnect"};
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_reconnect_timer));

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    /* We keep credentials ourselves; don't let the driver persist copies. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, event_handler, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    sta_apply_config();
    s_ip_lost_at = esp_timer_get_time();
    ESP_ERROR_CHECK(esp_wifi_start());
    /* No modem sleep: keeps latency and throughput steady while printing. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    xTaskCreate(supervisor_task, "wifi_sup", 3072, NULL, 3, NULL);
    return ESP_OK;
}

bool wifi_sta_has_ip(void)
{
    return s_has_ip;
}

bool wifi_ap_active(void)
{
    return s_ap_on;
}

void wifi_get_ssid(char *out, size_t out_len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(out, s_ssid, out_len);
    xSemaphoreGive(s_lock);
}

int wifi_scan(wifi_ap_record_t *out, int max)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_scanning = true;
    if (s_ap_on) {
        s_ap_last_used_at = esp_timer_get_time();
    }
    /* A station that is busy trying to connect refuses to scan. */
    if (!s_has_ip) {
        esp_timer_stop(s_reconnect_timer);
        esp_wifi_disconnect(); /* s_scanning keeps the handler from reconnecting */
    }
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 4 && err != ESP_OK; i++) {
        err = esp_wifi_scan_start(NULL, true);
        if (err != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
    uint16_t n = 0;
    if (err == ESP_OK) {
        n = max;
        esp_wifi_scan_get_ap_records(&n, out);
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    }
    s_scanning = false;
    if (!s_has_ip && s_ssid[0]) {
        esp_wifi_connect();
    }
    xSemaphoreGive(s_lock);
    return n;
}

esp_err_t wifi_set_credentials(const char *ssid, const char *password)
{
    if (!ssid[0] || strlen(ssid) > 32 || strlen(password) > 64 ||
        (password[0] && strlen(password) < 8)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = creds_save(ssid, password);
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_pass, password, sizeof(s_pass));
    esp_timer_stop(s_reconnect_timer);
    /* Only a connected (or connecting) station reports a disconnect. */
    wifi_ap_record_t cur;
    s_expect_disconnect = esp_wifi_sta_get_ap_info(&cur) == ESP_OK;
    esp_wifi_disconnect();
    sta_apply_config();
    s_has_ip = false;
    s_ip_lost_at = esp_timer_get_time();
    esp_wifi_connect();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "new network \"%s\" saved, connecting", ssid);
    return ESP_OK;
}

bool wifi_is_ap_local_addr(uint32_t addr)
{
    if (!s_ap_netif) {
        return false;
    }
    esp_netif_ip_info_t ip;
    return esp_netif_get_ip_info(s_ap_netif, &ip) == ESP_OK && ip.ip.addr == addr;
}
