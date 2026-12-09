/* Asynchronous log output for the bridge; see app_log.c. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Route esp_log output through a ring buffer and a low-priority writer task. Call early, once. */
void app_log_start(void);

/* Lines dropped because the ring was full, since boot. */
uint32_t app_log_dropped(void);

/* Diagnostics: false writes every line synchronously again (the default output). */
void app_log_set_async(bool on);
bool app_log_async(void);
