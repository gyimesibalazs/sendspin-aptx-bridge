/*
 * The address found by inquiry, kept in a small NVS entry of our own so a
 * reboot reconnects without searching again. The settings component may keep
 * its own copy (BT_SOURCE_EVT_PEER_FOUND); this one only covers the time
 * until it does.
 */

#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#include "bt_source_priv.h"

static const char *TAG = "bt_source";

#define NVS_NS        "bt_source"
#define NVS_KEY_ADDR  "peer_addr"
#define NVS_KEY_NAME  "peer_name"

bool bt_nvs_load_peer(uint8_t addr[6], char *name, size_t name_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 6;
    bool ok = nvs_get_blob(h, NVS_KEY_ADDR, addr, &len) == ESP_OK && len == 6;
    if (ok && name != NULL && name_len > 0) {
        size_t n = name_len;
        if (nvs_get_str(h, NVS_KEY_NAME, name, &n) != ESP_OK) {
            name[0] = '\0';
        }
    }
    nvs_close(h);
    return ok;
}

void bt_nvs_store_peer(const uint8_t addr[6], const char *name)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY_ADDR, addr, 6);
        if (err == ESP_OK) {
            err = nvs_set_str(h, NVS_KEY_NAME, name != NULL ? name : "");
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "storing the peer address failed: %s", esp_err_to_name(err));
    }
}

void bt_nvs_forget_peer(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_ADDR);
        nvs_erase_key(h, NVS_KEY_NAME);
        nvs_commit(h);
        nvs_close(h);
    }
}
