/* In-memory cfg_port; see fake_port.h. Single-threaded tests: the lock
 * only checks that lock and unlock pair up. */

#include "fake_port.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "cfg_port.h"

enum { T_STR, T_BLOB, T_U32 };

typedef struct {
    bool used;
    char key[16];
    int type;
    uint8_t data[512];
    size_t len;
} entry_t;

#define MAX_ENTRIES 32

static entry_t s_e[MAX_ENTRIES];
static esp_err_t s_open_err;
static esp_err_t s_write_err;
static unsigned s_writes;
static int s_lock_depth;
static uint8_t s_mac[6] = { 0x24, 0x0a, 0xc4, 0x12, 0xab, 0xcd };
static bool s_psram = true;

void fake_reset(void)
{
    memset(s_e, 0, sizeof(s_e));
    s_open_err = ESP_OK;
    s_write_err = ESP_OK;
    s_writes = 0;
    s_psram = true;
}

void fake_fail_open(esp_err_t err) { s_open_err = err; }
void fake_fail_writes(esp_err_t err) { s_write_err = err; }
unsigned fake_write_count(void) { return s_writes; }
void fake_set_mac(const uint8_t mac[6]) { memcpy(s_mac, mac, 6); }
void fake_set_psram(bool present) { s_psram = present; }

static entry_t *find(const char *key)
{
    for (int i = 0; i < MAX_ENTRIES; ++i) {
        if (s_e[i].used && strcmp(s_e[i].key, key) == 0) {
            return &s_e[i];
        }
    }
    return NULL;
}

static void put(const char *key, int type, const void *data, size_t len)
{
    assert(strlen(key) <= 15); /* NVS key limit */
    assert(len <= sizeof(s_e[0].data));
    entry_t *e = find(key);
    for (int i = 0; e == NULL && i < MAX_ENTRIES; ++i) {
        if (!s_e[i].used) {
            e = &s_e[i];
        }
    }
    assert(e != NULL);
    e->used = true;
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->type = type;
    memcpy(e->data, data, len);
    e->len = len;
}

void fake_put_str(const char *key, const char *val) { put(key, T_STR, val, strlen(val) + 1); }
void fake_put_u32(const char *key, uint32_t val) { put(key, T_U32, &val, sizeof(val)); }
void fake_put_blob(const char *key, const void *buf, size_t len) { put(key, T_BLOB, buf, len); }
bool fake_has(const char *key) { return find(key) != NULL; }

/* --- cfg_port.h ---------------------------------------------------------- */

esp_err_t cfg_port_open(const char *ns)
{
    (void)ns;
    return s_open_err;
}

esp_err_t cfg_port_get_str(const char *key, char *buf, size_t len)
{
    entry_t *e = find(key);
    if (e == NULL || e->type != T_STR) {
        return ESP_ERR_NOT_FOUND;
    }
    if (e->len > len) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buf, e->data, e->len);
    return ESP_OK;
}

esp_err_t cfg_port_get_blob(const char *key, void *buf, size_t len)
{
    entry_t *e = find(key);
    if (e == NULL || e->type != T_BLOB) {
        return ESP_ERR_NOT_FOUND;
    }
    if (e->len != len) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buf, e->data, len);
    return ESP_OK;
}

esp_err_t cfg_port_get_u32(const char *key, uint32_t *val)
{
    entry_t *e = find(key);
    if (e == NULL || e->type != T_U32) {
        return ESP_ERR_NOT_FOUND;
    }
    memcpy(val, e->data, sizeof(*val));
    return ESP_OK;
}

static esp_err_t write_gate(void)
{
    assert(s_lock_depth == 1); /* writes happen under the store's lock */
    if (s_write_err != ESP_OK) {
        return s_write_err;
    }
    s_writes++;
    return ESP_OK;
}

esp_err_t cfg_port_set_str(const char *key, const char *val)
{
    esp_err_t err = write_gate();
    if (err == ESP_OK) {
        fake_put_str(key, val);
    }
    return err;
}

esp_err_t cfg_port_set_blob(const char *key, const void *buf, size_t len)
{
    esp_err_t err = write_gate();
    if (err == ESP_OK) {
        fake_put_blob(key, buf, len);
    }
    return err;
}

esp_err_t cfg_port_set_u32(const char *key, uint32_t val)
{
    esp_err_t err = write_gate();
    if (err == ESP_OK) {
        fake_put_u32(key, val);
    }
    return err;
}

esp_err_t cfg_port_erase_key(const char *key)
{
    esp_err_t err = write_gate();
    entry_t *e = find(key);
    if (err == ESP_OK && e) {
        e->used = false;
    }
    return err;
}

esp_err_t cfg_port_erase_all(void)
{
    esp_err_t err = write_gate();
    if (err == ESP_OK) {
        memset(s_e, 0, sizeof(s_e));
    }
    return err;
}

esp_err_t cfg_port_commit(void)
{
    assert(s_lock_depth == 1);
    return s_write_err;
}

void cfg_port_lock(void)
{
    assert(s_lock_depth == 0); /* the store never nests its lock */
    s_lock_depth++;
}

void cfg_port_unlock(void)
{
    assert(s_lock_depth == 1);
    s_lock_depth--;
}

bool cfg_port_has_psram(void)
{
    return s_psram;
}

void cfg_port_get_mac(uint8_t mac[6])
{
    memcpy(mac, s_mac, 6);
}

const char *cfg_port_err_name(esp_err_t err)
{
    static char buf[16];
    snprintf(buf, sizeof(buf), "0x%x", (unsigned)err);
    return buf;
}
