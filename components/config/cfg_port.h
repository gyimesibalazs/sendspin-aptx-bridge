/*
 * Platform layer of the settings store: key/value storage, a lock, the MAC
 * address and logging. cfg_port_esp.c implements it on NVS and FreeRTOS;
 * the host tests link an in-memory fake (test/host/config/fake_port.c).
 *
 * Storage calls refer to the one namespace opened by cfg_port_open(). Get
 * functions return ESP_ERR_NOT_FOUND when the key is absent and another
 * error when it exists but cannot be read into the given buffer (wrong type
 * or too long), which the caller treats as "use the default". Set and erase
 * functions do not commit; cfg_port_commit() does.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifndef ESP_ERR_NOT_FOUND
#define ESP_ERR_NOT_FOUND 0x105
#endif

esp_err_t cfg_port_open(const char *ns);
esp_err_t cfg_port_get_str(const char *key, char *buf, size_t len);
esp_err_t cfg_port_set_str(const char *key, const char *val);
/* Succeeds only when the stored blob is exactly len bytes. */
esp_err_t cfg_port_get_blob(const char *key, void *buf, size_t len);
esp_err_t cfg_port_set_blob(const char *key, const void *buf, size_t len);
esp_err_t cfg_port_get_u32(const char *key, uint32_t *val);
esp_err_t cfg_port_set_u32(const char *key, uint32_t val);
/* An absent key is not an error. */
esp_err_t cfg_port_erase_key(const char *key);
esp_err_t cfg_port_erase_all(void);
esp_err_t cfg_port_commit(void);

/* Recursive lock is not needed: the store never calls out while holding it. */
void cfg_port_lock(void);
void cfg_port_unlock(void);

/* Station MAC (for the default player name). */
void cfg_port_get_mac(uint8_t mac[6]);

/* True when external RAM (PSRAM) is available to the heap; board-dependent
 * defaults are chosen from it. */
bool cfg_port_has_psram(void);

const char *cfg_port_err_name(esp_err_t err);

#ifdef ESP_PLATFORM
#include "esp_log.h"
#define CFG_LOGI(tag, ...) ESP_LOGI(tag, __VA_ARGS__)
#define CFG_LOGW(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
#else
#include <stdio.h>
#define CFG_LOGI(tag, ...) ((void)(tag))
#define CFG_LOGW(tag, ...) (fprintf(stderr, "W %s: ", tag), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#endif
