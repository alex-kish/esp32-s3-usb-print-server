#include "log_buffer.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static char *s_buf;
static size_t s_size;
static size_t s_head;   /* next write position */
static bool s_wrapped;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig_vprintf;

static void append(const char *data, size_t len)
{
    if (len >= s_size) {
        data += len - (s_size - 1);
        len = s_size - 1;
    }
    portENTER_CRITICAL(&s_mux);
    size_t first = s_size - s_head;
    if (len < first) {
        first = len;
    }
    memcpy(s_buf + s_head, data, first);
    memcpy(s_buf, data + first, len - first);
    s_head += len;
    if (s_head >= s_size) {
        s_head -= s_size;
        s_wrapped = true;
    }
    portEXIT_CRITICAL(&s_mux);
}

static int log_vprintf(const char *fmt, va_list args)
{
    char line[256];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > 0) {
        append(line, n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
    }
    return s_orig_vprintf(fmt, args);
}

void log_buffer_init(size_t size)
{
    s_buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (s_buf == NULL) {
        size = 4096;
        s_buf = malloc(size);
    }
    if (s_buf == NULL) {
        return;
    }
    s_size = size;
    s_orig_vprintf = esp_log_set_vprintf(log_vprintf);
}

size_t log_buffer_read(char *out, size_t out_size)
{
    if (s_buf == NULL || out_size == 0) {
        return 0;
    }
    size_t n;
    portENTER_CRITICAL(&s_mux);
    if (!s_wrapped) {
        n = s_head < out_size ? s_head : out_size;
        memcpy(out, s_buf + s_head - n, n);
    } else {
        /* oldest data starts at s_head */
        n = s_size < out_size ? s_size : out_size;
        size_t start = (s_head + s_size - n) % s_size;
        size_t first = s_size - start;
        if (first > n) {
            first = n;
        }
        memcpy(out, s_buf + start, first);
        memcpy(out + first, s_buf, n - first);
    }
    portEXIT_CRITICAL(&s_mux);
    return n;
}
