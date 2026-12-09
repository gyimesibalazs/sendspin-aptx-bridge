/*
 * In-memory replacement for components/config/cfg_port_esp.c (NVS,
 * FreeRTOS mutex, MAC). Behaves like NVS where the settings store depends
 * on it: typed entries, a typed read of a key stored with another type
 * reports "not found", a string read into a short buffer fails, and nothing
 * is lost between cfg_test_forget() and the next cfg_init(), which is how
 * the tests model a reboot.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Empties the store, clears every injected fault and reports PSRAM. */
void fake_reset(void);
/* Next cfg_port_open() returns err (ESP_OK to undo). */
void fake_fail_open(esp_err_t err);
/* Every set/erase/commit returns err while set (ESP_OK to undo). */
void fake_fail_writes(esp_err_t err);
/* Number of successful set/erase calls since fake_reset(). */
unsigned fake_write_count(void);
void fake_set_mac(const uint8_t mac[6]);
/* What cfg_port_has_psram() reports (true after fake_reset()). */
void fake_set_psram(bool present);

/* Seed or inspect the store directly (bypassing the settings code). */
void fake_put_str(const char *key, const char *val);
void fake_put_u32(const char *key, uint32_t val);
void fake_put_blob(const char *key, const void *buf, size_t len);
bool fake_has(const char *key);
