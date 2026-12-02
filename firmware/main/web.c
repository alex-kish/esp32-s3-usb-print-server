#include "web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "log_buffer.h"
#include "raw_server.h"
#include "usb_printer.h"
#include "wifi.h"

static const char *TAG = "web";

#define LOG_COPY_SIZE (32 * 1024)

/* Compare without an early exit, so timing does not leak the password. */
static bool secret_equal(const char *a, const char *b)
{
    const size_t la = strlen(a), lb = strlen(b);
    unsigned diff = la ^ lb;
    for (size_t i = 0; i < la; i++) {
        diff |= (unsigned char)a[i] ^ (unsigned char)b[i % (lb ? lb : 1)];
    }
    return diff == 0;
}

static bool check_password(httpd_req_t *req)
{
    const char *expected = CONFIG_PS_OTA_PASSWORD;
    if (expected[0] == '\0') {
        return true;
    }
    char got[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Password", got, sizeof(got)) == ESP_OK &&
        secret_equal(got, expected)) {
        return true;
    }
    ESP_LOGW(TAG, "%s: wrong or missing password", req->uri);
    /* Slow down guessing: the server handles one request at a time. */
    vTaskDelay(pdMS_TO_TICKS(1000));
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "wrong or missing X-Password header\n");
    return false;
}

static esp_err_t status_get(httpd_req_t *req)
{
    char *text = malloc(1536);
    char *log = heap_caps_malloc(LOG_COPY_SIZE, MALLOC_CAP_SPIRAM);
    if (!text || !log) {
        free(text);
        free(log);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    char usb[160];
    usb_printer_status_text(usb, sizeof(usb));

    char model[300] = "no printer seen since boot";
    usb_printer_id_t id;
    if (usb_printer_get_id(&id)) {
        snprintf(model, sizeof(model), "%.47s | %.95s | languages: %.120s",
                 id.mfg, id.des[0] ? id.des : id.mdl, id.cmd[0] ? id.cmd : "-");
    }

    char ip[16] = "-";
    esp_netif_ip_info_t ip_info;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && esp_netif_get_ip_info(sta, &ip_info) == ESP_OK) {
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
    }
    char ssid[33];
    wifi_get_ssid(ssid, sizeof(ssid));
    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }

    uint32_t jobs_ok, jobs_failed;
    raw_server_job_counts(&jobs_ok, &jobs_failed);
    const esp_app_desc_t *app = esp_app_get_description();
    const int64_t up = esp_timer_get_time() / 1000000;

    int n = snprintf(text, 1536,
        "ESP32-S3 USB print server\n"
        "=========================\n"
        "firmware : %s (%s %s)\n"
        "uptime   : %lldd %02lld:%02lld:%02lld\n"
        "wifi     : \"%s\", %s, RSSI %d dBm%s\n"
        "usb      : %s\n"
        "model    : %s\n"
        "printing : %s\n"
        "jobs     : %lu ok, %lu failed, %llu bytes sent to printer, %lu USB errors\n"
        "free RAM : %u KB internal, %u KB PSRAM\n"
        "\n--- log ---\n",
        app->version, app->date, app->time,
        up / 86400, (up / 3600) % 24, (up / 60) % 60, up % 60,
        ssid, ip, rssi, wifi_ap_active() ? ", setup AP ON" : "", usb, model,
        raw_server_job_active() ? "yes" : "no",
        (unsigned long)jobs_ok, (unsigned long)jobs_failed,
        (unsigned long long)usb_printer_bytes_sent(),
        (unsigned long)usb_printer_error_count(),
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    size_t log_len = log_buffer_read(log, LOG_COPY_SIZE);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, text, n);
    httpd_resp_send_chunk(req, log, log_len);
    httpd_resp_send_chunk(req, NULL, 0);

    free(text);
    free(log);
    return ESP_OK;
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    if (!check_password(req)) {
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "rebooting\n");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t ota_post(httpd_req_t *req)
{
    if (!check_password(req)) {
        return ESP_OK;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition\n");
    }
    if (req->content_len == 0 || req->content_len > part->size) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad firmware size\n");
    }

    ESP_LOGI(TAG, "OTA: receiving %u bytes into %s", (unsigned)req->content_len, part->label);
    esp_ota_handle_t ota;
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }

    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory\n");
    }
    size_t remaining = req->content_len;
    int timeouts = 0;
    while (remaining > 0 && err == ESP_OK) {
        int r = httpd_req_recv(req, buf, MIN(remaining, 4096));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            /* recv_wait_timeout is 15 s; give up on a stalled upload after a minute. */
            if (++timeouts >= 4) {
                err = ESP_ERR_TIMEOUT;
                break;
            }
            continue;
        }
        timeouts = 0;
        if (r <= 0) {
            err = ESP_FAIL;
            break;
        }
        err = esp_ota_write(ota, buf, r);
        remaining -= r;
    }
    free(buf);

    if (err != ESP_OK) {
        esp_ota_abort(ota);
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "upload failed\n");
    }
    err = esp_ota_end(ota); /* checks the image's integrity */
    if (err == ESP_OK) {
        /* ...but not that it is this project: refuse some other firmware. */
        esp_app_desc_t desc;
        err = esp_ota_get_partition_description(part, &desc);
        if (err == ESP_OK &&
            strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) != 0) {
            ESP_LOGE(TAG, "OTA: image is \"%.32s\", not this project", desc.project_name);
            err = ESP_ERR_INVALID_VERSION;
        }
    }
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(part);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA image rejected: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "image rejected\n");
    }

    ESP_LOGI(TAG, "OTA done, rebooting into %s", part->label);
    httpd_resp_sendstr(req, "OK, rebooting into the new firmware\n");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}


/* --- Wi-Fi setup page ---------------------------------------------------- */

static const char SETUP_HTML[] =
"<!doctype html><html lang=ru><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>Настройка Wi-Fi</title><style>"
"body{font:16px system-ui,sans-serif;max-width:28em;margin:1.5em auto;padding:0 1em;color:#222;background:#fafafa}"
"@media(prefers-color-scheme:dark){body{color:#ddd;background:#1b1b1b}input,select,button{color:#ddd;background:#2a2a2a;border-color:#555}}"
"label{display:block;margin:.9em 0 .3em}input,select,button{font:inherit;width:100%;box-sizing:border-box;padding:.5em;border:1px solid #aaa;border-radius:6px}"
"button{margin-top:1.2em;cursor:pointer}#msg{margin-top:1em;white-space:pre-wrap}small{color:#888}"
"</style></head><body><h2>Настройка Wi-Fi</h2>"
"<p>Сейчас: <b id=cur></b></p>"
"<button type=button id=scan>Найти сети</button>"
"<form id=f><label>Сеть</label><select id=list><option value=''>— выберите или введите ниже —</option></select>"
"<label>Имя сети (SSID)</label><input name=ssid id=ssid maxlength=32 required>"
"<label>Пароль сети</label><input name=pass type=password maxlength=64>"
"<label>Пароль администратора <small>(пароль OTA)</small></label><input name=admin type=password required>"
"<button>Сохранить и подключиться</button></form><div id=msg></div>"
"<script>"
"const $=id=>document.getElementById(id);"
"fetch('/scan?cur=1').then(r=>r.json()).then(j=>$('cur').textContent=j.current||'не задана');"
"$('scan').onclick=async()=>{$('scan').disabled=true;$('scan').textContent='Ищу…';"
"try{const j=await (await fetch('/scan')).json();const l=$('list');l.length=1;"
"j.networks.forEach(n=>{const o=new Option(n.ssid+'  ('+n.rssi+' dBm'+(n.open?', открытая':'')+')',n.ssid);l.add(o)});}"
"catch(e){$('msg').textContent='Ошибка поиска: '+e}"
"$('scan').disabled=false;$('scan').textContent='Найти сети'};"
"$('list').onchange=e=>{if(e.target.value)$('ssid').value=e.target.value};"
"$('f').onsubmit=async e=>{e.preventDefault();$('msg').textContent='Сохраняю…';"
"const r=await fetch('/wifi',{method:'POST',body:new URLSearchParams(new FormData($('f')))});"
"$('msg').textContent=await r.text()};"
"</script></body></html>";

static esp_err_t setup_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, SETUP_HTML, sizeof(SETUP_HTML) - 1);
}

/* Append s to a JSON string literal being built in out. */
static size_t json_str(char *out, size_t pos, size_t cap, const char *s)
{
    if (pos < cap) {
        out[pos++] = '"';
    }
    for (; *s && pos + 7 < cap; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[pos++] = '\\';
            out[pos++] = c;
        } else if (c < 0x20) {
            pos += snprintf(out + pos, cap - pos, "\\u%04x", c);
        } else {
            out[pos++] = c;
        }
    }
    if (pos < cap) {
        out[pos++] = '"';
    }
    return pos;
}

#define SCAN_MAX 24

static esp_err_t scan_get(httpd_req_t *req)
{
    const size_t cap = 2048;
    char *out = malloc(cap);
    wifi_ap_record_t *recs = calloc(SCAN_MAX, sizeof(*recs));
    if (!out || !recs) {
        free(out);
        free(recs);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }

    char ssid[33];
    wifi_get_ssid(ssid, sizeof(ssid));
    size_t pos = snprintf(out, cap, "{\"current\":");
    pos = json_str(out, pos, cap, ssid);
    pos += snprintf(out + pos, cap - pos, ",\"networks\":[");

    char q[16];
    const bool only_current = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK;
    if (!only_current) {
        const int n = wifi_scan(recs, SCAN_MAX);
        bool first = true;
        for (int i = 0; i < n; i++) {
            const char *name = (const char *)recs[i].ssid;
            if (!name[0]) {
                continue; /* hidden network */
            }
            bool dup = false; /* records come strongest first */
            for (int j = 0; j < i && !dup; j++) {
                dup = strcmp(name, (const char *)recs[j].ssid) == 0;
            }
            if (dup || pos + 120 > cap) {
                continue;
            }
            pos += snprintf(out + pos, cap - pos, "%s{\"ssid\":", first ? "" : ",");
            pos = json_str(out, pos, cap, name);
            pos += snprintf(out + pos, cap - pos, ",\"rssi\":%d,\"open\":%s}", recs[i].rssi,
                            recs[i].authmode == WIFI_AUTH_OPEN ? "true" : "false");
            first = false;
        }
    }
    pos += snprintf(out + pos, cap - pos, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, out, pos);
    free(out);
    free(recs);
    return err;
}

/* Decode application/x-www-form-urlencoded in place. */
static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            const char h[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = '\0';
}

typedef struct {
    char ssid[33];
    char pass[65];
} new_creds_t;

static void apply_creds_task(void *arg)
{
    new_creds_t *c = arg;
    vTaskDelay(pdMS_TO_TICKS(500)); /* let the HTTP response go out first */
    wifi_set_credentials(c->ssid, c->pass);
    memset(c, 0, sizeof(*c));
    free(c);
    vTaskDelete(NULL);
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    if (CONFIG_PS_OTA_PASSWORD[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                                   "Задайте пароль OTA в menuconfig: без него смена Wi-Fi отключена.\n");
    }
    char body[1024];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request\n");
    }
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';

    /* Values arrive percent-encoded (a Cyrillic letter is 6 bytes), so read
     * them into roomy buffers and check the lengths after decoding. */
    char admin[200] = {0}, ssid[200] = {0}, pass[200] = {0};
    const bool parsed =
        httpd_query_key_value(body, "admin", admin, sizeof(admin)) == ESP_OK &&
        httpd_query_key_value(body, "ssid", ssid, sizeof(ssid)) == ESP_OK &&
        httpd_query_key_value(body, "pass", pass, sizeof(pass)) != ESP_ERR_HTTPD_RESULT_TRUNC;
    memset(body, 0, sizeof(body));
    url_decode(admin);
    url_decode(ssid);
    url_decode(pass);

    new_creds_t *c = calloc(1, sizeof(*c));
    if (!c) {
        memset(admin, 0, sizeof(admin));
        memset(pass, 0, sizeof(pass));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    const bool fits = parsed && strlen(ssid) < sizeof(c->ssid) && strlen(pass) < sizeof(c->pass);
    if (fits) {
        strlcpy(c->ssid, ssid, sizeof(c->ssid));
        strlcpy(c->pass, pass, sizeof(c->pass));
    }
    memset(pass, 0, sizeof(pass));

    const bool ok = secret_equal(admin, CONFIG_PS_OTA_PASSWORD);
    memset(admin, 0, sizeof(admin));
    if (!ok) {
        free(c);
        ESP_LOGW(TAG, "/wifi: wrong admin password");
        vTaskDelay(pdMS_TO_TICKS(1000));
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Неверный пароль администратора.\n");
    }
    if (!fits) {
        free(c);
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Слишком длинные имя сети или пароль: имя — до 32 байт "
                                       "(русская буква занимает 2), пароль — до 64 символов.\n");
    }
    if (!c->ssid[0] || (c->pass[0] && strlen(c->pass) < 8)) {
        free(c);
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "Нужно имя сети; пароль сети — от 8 символов или пустой для открытой сети.\n");
    }

    char reply[512];
    snprintf(reply, sizeof(reply),
             "Сохранено. Плата подключается к «%s».\n"
             "Через полминуты она будет доступна в этой сети как http://%s.local/\n"
             "Если подключиться не удастся, точка доступа %s-setup останется включённой.\n",
             c->ssid, CONFIG_PS_HOSTNAME, CONFIG_PS_HOSTNAME);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, reply);
    if (xTaskCreate(apply_creds_task, "wifi_apply", 3072, c, 5, NULL) != pdPASS) {
        free(c);
    }
    return ESP_OK;
}

esp_err_t web_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 15;

    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        return err;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = status_get},
        {.uri = "/ota", .method = HTTP_POST, .handler = ota_post},
        {.uri = "/reboot", .method = HTTP_POST, .handler = reboot_post},
        {.uri = "/setup", .method = HTTP_GET, .handler = setup_get},
        {.uri = "/scan", .method = HTTP_GET, .handler = scan_get},
        {.uri = "/wifi", .method = HTTP_POST, .handler = wifi_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    ESP_LOGI(TAG, "status page on http://%s.local/", CONFIG_PS_HOSTNAME);
    return ESP_OK;
}
