/* cfg_port.h on NVS and FreeRTOS. */

#include "cfg_port.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static nvs_handle_t s_nvs;
static bool s_open;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;

static esp_err_t map(esp_err_t err)
{
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_ERR_NOT_FOUND : err;
}

esp_err_t cfg_port_open(const char *ns)
{
    if (s_open) {
        return ESP_OK;
    }
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &s_nvs);
    s_open = err == ESP_OK;
    return err;
}

esp_err_t cfg_port_get_str(const char *key, char *buf, size_t len)
{
    size_t n = len;
    return map(nvs_get_str(s_nvs, key, buf, &n));
}

esp_err_t cfg_port_set_str(const char *key, const char *val)
{
    return nvs_set_str(s_nvs, key, val);
}

esp_err_t cfg_port_get_blob(const char *key, void *buf, size_t len)
{
    size_t n = 0;
    esp_err_t err = nvs_get_blob(s_nvs, key, NULL, &n);
    if (err != ESP_OK) {
        return map(err);
    }
    if (n != len) {
        return ESP_ERR_INVALID_SIZE;
    }
    return map(nvs_get_blob(s_nvs, key, buf, &n));
}

esp_err_t cfg_port_set_blob(const char *key, const void *buf, size_t len)
{
    return nvs_set_blob(s_nvs, key, buf, len);
}

esp_err_t cfg_port_get_u32(const char *key, uint32_t *val)
{
    return map(nvs_get_u32(s_nvs, key, val));
}

esp_err_t cfg_port_set_u32(const char *key, uint32_t val)
{
    return nvs_set_u32(s_nvs, key, val);
}

esp_err_t cfg_port_erase_key(const char *key)
{
    esp_err_t err = nvs_erase_key(s_nvs, key);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

esp_err_t cfg_port_erase_all(void)
{
    return nvs_erase_all(s_nvs);
}

esp_err_t cfg_port_commit(void)
{
    return nvs_commit(s_nvs);
}

void cfg_port_lock(void)
{
    /* First use comes from cfg_init(), before any other task can call in. */
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

void cfg_port_unlock(void)
{
    xSemaphoreGive(s_lock);
}

void cfg_port_get_mac(uint8_t mac[6])
{
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        memset(mac, 0, 6);
    }
}

bool cfg_port_has_psram(void)
{
    return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
}

const char *cfg_port_err_name(esp_err_t err)
{
    return esp_err_to_name(err);
}
