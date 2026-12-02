#pragma once

#include <stddef.h>

/* Keeps a copy of everything ESP_LOGx prints in a RAM ring buffer, so the
 * log can be read over the network (the UART console is not reachable when
 * the board sits next to the printer). */
void log_buffer_init(size_t size);

/* Copy the buffered log (oldest first) into out; returns bytes written. */
size_t log_buffer_read(char *out, size_t out_size);
