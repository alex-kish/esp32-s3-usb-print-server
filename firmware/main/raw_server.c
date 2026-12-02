#include "raw_server.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "usb_printer.h"
#include "wifi.h"

static const char *TAG = "raw_server";

#define RECV_BUF_SIZE 8192
/* The server takes one job at a time, so a client that connects and then
 * sends nothing would block everyone else. Drop it after this long; it is
 * generous because CUPS connects while its filters may still be rendering. */
#define IDLE_TIMEOUT_US (300LL * 1000000)

static volatile bool s_job_active;
static volatile uint32_t s_jobs_ok;
static volatile uint32_t s_jobs_failed;

bool raw_server_job_active(void)
{
    return s_job_active;
}

void raw_server_job_counts(uint32_t *ok, uint32_t *failed)
{
    *ok = s_jobs_ok;
    *failed = s_jobs_failed;
}

static bool printer_ok(uint32_t generation)
{
    return usb_printer_is_ready() && usb_printer_generation() == generation;
}

static void handle_job(int sock, const char *peer, uint8_t *buf)
{
    const uint32_t gen = usb_printer_generation();
    const uint32_t errors_at_start = usb_printer_error_count();
    const int64_t t0 = esp_timer_get_time();
    size_t total = 0;
    bool ok = true;
    int64_t last_data = t0;

    ESP_LOGI(TAG, "job from %s started", peer);

    for (;;) {
        int n = recv(sock, buf, RECV_BUF_SIZE, 0);
        if (n == 0) {
            break; /* client finished sending */
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!printer_ok(gen)) {
                    ok = false;
                    break;
                }
                if (esp_timer_get_time() - last_data > IDLE_TIMEOUT_US) {
                    ESP_LOGW(TAG, "%s sent nothing for %lld s, dropping the connection",
                             peer, IDLE_TIMEOUT_US / 1000000);
                    ok = false;
                    break;
                }
                continue;
            }
            ESP_LOGW(TAG, "recv error: errno %d", errno);
            ok = false;
            break;
        }

        last_data = esp_timer_get_time();
        size_t off = 0;
        while (off < (size_t)n) {
            if (!printer_ok(gen)) {
                ok = false;
                break;
            }
            off += usb_printer_write(buf + off, n - off, 1000);
        }
        if (!ok) {
            break;
        }
        total += n;
    }

    /* Keep the connection open until the data has reached the printer:
     * CUPS shows the job as printing until we close. */
    while (ok && !usb_printer_wait_idle(1000)) {
        if (!printer_ok(gen)) {
            ok = false;
        }
    }

    const double secs = (esp_timer_get_time() - t0) / 1e6;
    const uint32_t usb_errors = usb_printer_error_count() - errors_at_start;
    if (total == 0) {
        /* A connection that carried no data (port check, driver probe,
         * idle client) is not a print job. */
        ESP_LOGI(TAG, "connection from %s closed without data", peer);
    } else if (ok && usb_errors == 0) {
        s_jobs_ok++;
        ESP_LOGI(TAG, "job from %s done: %u bytes in %.1f s", peer, (unsigned)total, secs);
    } else {
        s_jobs_failed++;
        ESP_LOGE(TAG, "job from %s aborted after %u bytes (%s, %u USB errors)", peer,
                 (unsigned)total, printer_ok(gen) ? "network error or idle client" : "printer disconnected",
                 (unsigned)usb_errors);
    }
}

static void server_task(void *arg)
{
    const uint16_t port = (uint16_t)(uintptr_t)arg;
    uint8_t *buf = malloc(RECV_BUF_SIZE);
    assert(buf);

    int listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    assert(listen_sock >= 0);
    int one = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_sock, 2) != 0) {
        ESP_LOGE(TAG, "cannot listen on port %u: errno %d", port, errno);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "listening on TCP port %u", port);

    for (;;) {
        /* Don't take a job while there is nowhere to send it. The client's
         * connection waits in the backlog meanwhile. */
        if (!usb_printer_wait_ready(5000)) {
            continue;
        }

        struct sockaddr_in peer_addr;
        socklen_t peer_len = sizeof(peer_addr);
        int sock = accept(listen_sock, (struct sockaddr *)&peer_addr, &peer_len);
        if (sock < 0) {
            ESP_LOGW(TAG, "accept failed: errno %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        /* The setup AP is for configuration only: no printing through it. */
        struct sockaddr_in local_addr;
        socklen_t local_len = sizeof(local_addr);
        if (getsockname(sock, (struct sockaddr *)&local_addr, &local_len) == 0 &&
            wifi_is_ap_local_addr(local_addr.sin_addr.s_addr)) {
            ESP_LOGW(TAG, "refusing a job that came in through the setup AP");
            close(sock);
            continue;
        }

        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        /* Notice a computer that vanished mid-job (sleep, Wi-Fi loss). */
        int keepidle = 30, keepintvl = 5, keepcnt = 3;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
        setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));

        char peer[16];
        inet_ntoa_r(peer_addr.sin_addr, peer, sizeof(peer));
        s_job_active = true;
        handle_job(sock, peer, buf);
        s_job_active = false;

        shutdown(sock, SHUT_RDWR);
        close(sock);
    }
}

esp_err_t raw_server_start(uint16_t port)
{
    BaseType_t ok = xTaskCreatePinnedToCore(server_task, "raw_server", 6144,
                                            (void *)(uintptr_t)port, 5, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
