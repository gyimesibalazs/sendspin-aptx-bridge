/* Settings store; see include/cfg_settings.h. Platform calls go through
 * cfg_port.h, so this file is also built by the host tests. */

#include "cfg_settings.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "cfg_port.h"

static const char *TAG = "cfg";

/* NVS keys (at most 15 characters). */
#define NVS_SSID      "wifi_ssid"
#define NVS_PASS      "wifi_pass"
#define NVS_NAME      "name"
#define NVS_SPK_ADDR  "spk_addr"
#define NVS_SPK_NAME  "spk_name"
#define NVS_CODEC     "codec"
#define NVS_DELAY     "delay_ms"
#define NVS_RING      "ring_ms"
#define NVS_VOLUME    "volume"
#define NVS_TRANSPORT "transport"
#define NVS_SS_BUF    "ss_buf_kb"
#define NVS_SS_GUEST  "ss_guest"
#define NVS_BT_AFH    "bt_afh"
#define NVS_BT_MASTER "bt_master"
#define NVS_RATE      "rate_hz"
#define NVS_BITS      "bits"

typedef struct {
    char ssid[CFG_SSID_MAX];
    char password[CFG_PASSWORD_MAX];
    char name[CFG_PLAYER_NAME_MAX];
    bool name_is_default;
    char default_name[CFG_PLAYER_NAME_MAX];
    bool spk_addr_set;
    uint8_t spk_addr[6];
    char spk_name[CFG_SPEAKER_NAME_MAX];
    cfg_codec_t codec;
    uint32_t delay_ms;
    uint32_t ring_ms;
    uint32_t volume;
    cfg_transport_t transport;
    uint32_t sendspin_buf_kb;
    bool sendspin_guest;
    bool bt_afh_auto;
    bool bt_master;
    uint32_t rate;
    uint32_t bits;
} cache_t;

typedef struct {
    cfg_change_cb_t cb;
    void *ctx;
} listener_t;

static cache_t s_c;
static bool s_inited;
/* ESP_OK when the namespace is open; otherwise the reason it is not. */
static esp_err_t s_store_err = ESP_ERR_INVALID_STATE;
static listener_t s_listeners[CFG_MAX_LISTENERS];

/* ------------------------------------------------------------------------ */

static void set_defaults(cache_t *c)
{
    memset(c, 0, sizeof(*c));
    uint8_t mac[6];
    cfg_port_get_mac(mac);
    cfg_default_player_name(mac, c->default_name);
    strcpy(c->name, c->default_name);
    c->name_is_default = true;
    c->codec = CFG_CODEC_AUTO;
    c->delay_ms = CFG_DEFAULT_OUTPUT_DELAY_MS;
    c->ring_ms = cfg_port_has_psram() ? CFG_DEFAULT_RING_MS : CFG_DEFAULT_RING_MS_NO_PSRAM;
    c->volume = CFG_DEFAULT_VOLUME;
    c->transport = CFG_TRANSPORT_AUTO;
    c->sendspin_buf_kb = 0;
    c->sendspin_guest = false;
    c->bt_afh_auto = true;
    c->bt_master = true;
    /* Without PSRAM the pipe and the Bluetooth PCM buffer are internal RAM,
     * which 48 kHz and 24-bit samples would enlarge by more than half. */
    c->rate = cfg_port_has_psram() ? CFG_DEFAULT_RATE : CFG_DEFAULT_RATE_NO_PSRAM;
    c->bits = cfg_port_has_psram() ? CFG_DEFAULT_BITS : CFG_DEFAULT_BITS_NO_PSRAM;
}

static bool rate_valid(uint32_t hz)
{
    return hz == CFG_RATE_44K || hz == CFG_RATE_48K;
}

static bool bits_valid(uint32_t bits)
{
    return bits == 16 || bits == 24;
}

static bool sendspin_buf_valid(uint32_t kb)
{
    return kb == 0 || (kb >= CFG_SENDSPIN_BUF_MIN_KB && kb <= CFG_SENDSPIN_BUF_MAX_KB);
}

static void warn_bad(const char *key, esp_err_t err)
{
    if (err == ESP_OK) {
        CFG_LOGW(TAG, "stored %s is invalid, using the default", key);
    } else {
        CFG_LOGW(TAG, "cannot read %s (%s), using the default", key, cfg_port_err_name(err));
    }
}

/* Loads a string; returns true when a valid value was stored. */
static bool load_str(const char *key, char *buf, size_t len, bool (*valid)(const char *))
{
    char tmp[CFG_SPEAKER_NAME_MAX];
    if (len > sizeof(tmp)) {
        len = sizeof(tmp);
    }
    esp_err_t err = cfg_port_get_str(key, tmp, len);
    if (err == ESP_ERR_NOT_FOUND) {
        return false;
    }
    if (err != ESP_OK || !valid(tmp)) {
        warn_bad(key, err);
        return false;
    }
    strcpy(buf, tmp);
    return true;
}

static void load_u32(const char *key, uint32_t min, uint32_t max, uint32_t *field)
{
    uint32_t v;
    esp_err_t err = cfg_port_get_u32(key, &v);
    if (err == ESP_ERR_NOT_FOUND) {
        return;
    }
    if (err != ESP_OK || v < min || v > max) {
        warn_bad(key, err);
        return;
    }
    *field = v;
}

static bool ssid_or_empty_valid(const char *s)
{
    return s[0] == '\0' || cfg_ssid_valid(s);
}

static void load_all(cache_t *c)
{
    char ssid[CFG_SSID_MAX] = "";
    char pass[CFG_PASSWORD_MAX] = "";
    if (load_str(NVS_SSID, ssid, sizeof(ssid), ssid_or_empty_valid)) {
        load_str(NVS_PASS, pass, sizeof(pass), cfg_password_valid);
        strcpy(c->ssid, ssid);
        strcpy(c->password, pass);
    }

    if (load_str(NVS_NAME, c->name, sizeof(c->name), cfg_player_name_valid)) {
        c->name_is_default = false;
    }

    uint8_t addr[6];
    esp_err_t err = cfg_port_get_blob(NVS_SPK_ADDR, addr, sizeof(addr));
    if (err == ESP_OK) {
        char txt[CFG_BDADDR_STR_LEN];
        if (cfg_bdaddr_parse(cfg_bdaddr_format(addr, txt), c->spk_addr)) {
            c->spk_addr_set = true;
        } else {
            warn_bad(NVS_SPK_ADDR, ESP_OK);
        }
    } else if (err != ESP_ERR_NOT_FOUND) {
        warn_bad(NVS_SPK_ADDR, err);
    }
    load_str(NVS_SPK_NAME, c->spk_name, sizeof(c->spk_name), cfg_speaker_name_valid);

    uint32_t codec = CFG_CODEC_AUTO;
    load_u32(NVS_CODEC, CFG_CODEC_AUTO, CFG_CODEC_MAX, &codec);
    c->codec = (cfg_codec_t)codec;
    load_u32(NVS_DELAY, CFG_OUTPUT_DELAY_MIN_MS, CFG_OUTPUT_DELAY_MAX_MS, &c->delay_ms);
    load_u32(NVS_RING, CFG_RING_MIN_MS, CFG_RING_MAX_MS, &c->ring_ms);
    load_u32(NVS_VOLUME, 0, CFG_VOLUME_MAX, &c->volume);

    uint32_t transport = CFG_TRANSPORT_AUTO;
    load_u32(NVS_TRANSPORT, CFG_TRANSPORT_AUTO, CFG_TRANSPORT_PCM, &transport);
    c->transport = (cfg_transport_t)transport;
    uint32_t kb = 0;
    load_u32(NVS_SS_BUF, 0, CFG_SENDSPIN_BUF_MAX_KB, &kb);
    if (sendspin_buf_valid(kb)) {
        c->sendspin_buf_kb = kb;
    } else {
        warn_bad(NVS_SS_BUF, ESP_OK);
    }
    uint32_t guest = 0;
    load_u32(NVS_SS_GUEST, 0, 1, &guest);
    c->sendspin_guest = guest != 0;
    uint32_t afh = 1;
    load_u32(NVS_BT_AFH, 0, 1, &afh);
    c->bt_afh_auto = afh != 0;
    uint32_t master = 1;
    load_u32(NVS_BT_MASTER, 0, 1, &master);
    c->bt_master = master != 0;
    uint32_t rate = c->rate;
    load_u32(NVS_RATE, CFG_RATE_44K, CFG_RATE_48K, &rate);
    if (rate_valid(rate)) {
        c->rate = rate;
    } else {
        warn_bad(NVS_RATE, ESP_OK);
    }
    uint32_t bits = c->bits;
    load_u32(NVS_BITS, 16, 24, &bits);
    if (bits_valid(bits)) {
        c->bits = bits;
    } else {
        warn_bad(NVS_BITS, ESP_OK);
    }
}

esp_err_t cfg_init(void)
{
    if (s_inited) {
        return s_store_err;
    }
    cache_t c;
    set_defaults(&c);
    s_store_err = cfg_port_open(CFG_NVS_NAMESPACE);
    if (s_store_err == ESP_OK) {
        load_all(&c);
    } else {
        CFG_LOGW(TAG, "settings storage unavailable (%s): defaults in RAM, changes are not kept",
                 cfg_port_err_name(s_store_err));
    }
    cfg_port_lock();
    s_c = c;
    s_inited = true;
    cfg_port_unlock();
    CFG_LOGI(TAG, "settings loaded, player name \"%s\"", c.name);
    return s_store_err;
}

#ifdef CFG_HOST_TEST
/* Host tests only: forget the loaded state, as a reboot would, so a test can
 * call cfg_init() again on the same fake storage. */
void cfg_test_forget(void);
void cfg_test_forget(void)
{
    memset(&s_c, 0, sizeof(s_c));
    memset(s_listeners, 0, sizeof(s_listeners));
    s_inited = false;
    s_store_err = ESP_ERR_INVALID_STATE;
}
#endif

esp_err_t cfg_on_change(cfg_change_cb_t cb, void *ctx)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    cfg_port_lock();
    for (int i = 0; i < CFG_MAX_LISTENERS; ++i) {
        if (s_listeners[i].cb == NULL) {
            s_listeners[i].cb = cb;
            s_listeners[i].ctx = ctx;
            err = ESP_OK;
            break;
        }
    }
    cfg_port_unlock();
    return err;
}

static void notify(cfg_key_t key)
{
    listener_t copy[CFG_MAX_LISTENERS];
    cfg_port_lock();
    memcpy(copy, s_listeners, sizeof(copy));
    cfg_port_unlock();
    for (int i = 0; i < CFG_MAX_LISTENERS; ++i) {
        if (copy[i].cb) {
            copy[i].cb(key, copy[i].ctx);
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Getters */

bool cfg_get_wifi(char ssid[CFG_SSID_MAX], char password[CFG_PASSWORD_MAX])
{
    cfg_port_lock();
    bool set = s_c.ssid[0] != '\0';
    if (ssid) {
        strcpy(ssid, s_c.ssid);
    }
    if (password) {
        strcpy(password, s_c.password);
    }
    cfg_port_unlock();
    return set;
}

void cfg_get_player_name(char out[CFG_PLAYER_NAME_MAX])
{
    cfg_port_lock();
    strcpy(out, s_c.name);
    cfg_port_unlock();
}

void cfg_get_hostname(char out[CFG_HOSTNAME_MAX])
{
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);
    cfg_hostname_from_name(name, out);
}

bool cfg_get_speaker_addr(uint8_t addr[6])
{
    cfg_port_lock();
    bool set = s_c.spk_addr_set;
    if (set) {
        memcpy(addr, s_c.spk_addr, 6);
    }
    cfg_port_unlock();
    return set;
}

void cfg_get_speaker_name(char out[CFG_SPEAKER_NAME_MAX])
{
    cfg_port_lock();
    strcpy(out, s_c.spk_name);
    cfg_port_unlock();
}

static uint32_t get_u32(const uint32_t *field)
{
    cfg_port_lock();
    uint32_t v = *field;
    cfg_port_unlock();
    return v;
}

cfg_codec_t cfg_get_codec(void)
{
    cfg_port_lock();
    cfg_codec_t c = s_c.codec;
    cfg_port_unlock();
    return c;
}

uint32_t cfg_get_output_delay_ms(void)
{
    return get_u32(&s_c.delay_ms);
}

uint32_t cfg_get_ring_ms(void)
{
    return get_u32(&s_c.ring_ms);
}

uint32_t cfg_get_volume(void)
{
    return get_u32(&s_c.volume);
}

cfg_transport_t cfg_get_transport(void)
{
    cfg_port_lock();
    cfg_transport_t t = s_c.transport;
    cfg_port_unlock();
    return t;
}

uint32_t cfg_get_sendspin_buf_kb(void)
{
    return get_u32(&s_c.sendspin_buf_kb);
}

static bool get_bool(const bool *field)
{
    cfg_port_lock();
    bool on = *field;
    cfg_port_unlock();
    return on;
}

bool cfg_get_sendspin_guest(void)
{
    return get_bool(&s_c.sendspin_guest);
}

bool cfg_get_bt_afh_auto(void)
{
    return get_bool(&s_c.bt_afh_auto);
}

bool cfg_get_bt_master(void)
{
    return get_bool(&s_c.bt_master);
}

uint32_t cfg_get_rate(void)
{
    return get_u32(&s_c.rate);
}

uint32_t cfg_get_bits(void)
{
    return get_u32(&s_c.bits);
}

/* ------------------------------------------------------------------------ */
/* Setters. Pattern: validate, lock, compare, write + commit, update cache,
 * unlock, notify. */

static esp_err_t ready(void)
{
    return s_inited ? s_store_err : ESP_ERR_INVALID_STATE;
}

static esp_err_t put_str(const char *key, const char *val)
{
    return val[0] ? cfg_port_set_str(key, val) : cfg_port_erase_key(key);
}

esp_err_t cfg_set_wifi(const char *ssid, const char *password)
{
    if (password == NULL) {
        password = "";
    }
    if (!cfg_ssid_valid(ssid) || !cfg_password_valid(password)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (strcmp(s_c.ssid, ssid) == 0 && strcmp(s_c.password, password) == 0) {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = cfg_port_set_str(NVS_SSID, ssid);
    if (err == ESP_OK) {
        err = put_str(NVS_PASS, password);
    }
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        strcpy(s_c.ssid, ssid);
        strcpy(s_c.password, password);
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_WIFI);
    }
    return err;
}

esp_err_t cfg_clear_wifi(void)
{
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (s_c.ssid[0] == '\0' && s_c.password[0] == '\0') {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = cfg_port_erase_key(NVS_SSID);
    if (err == ESP_OK) {
        err = cfg_port_erase_key(NVS_PASS);
    }
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        s_c.ssid[0] = '\0';
        s_c.password[0] = '\0';
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_WIFI);
    }
    return err;
}

esp_err_t cfg_set_player_name(const char *name)
{
    bool to_default = name == NULL || name[0] == '\0';
    if (!to_default && !cfg_player_name_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (to_default ? s_c.name_is_default : (!s_c.name_is_default && strcmp(s_c.name, name) == 0)) {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = to_default ? cfg_port_erase_key(NVS_NAME) : cfg_port_set_str(NVS_NAME, name);
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        strcpy(s_c.name, to_default ? s_c.default_name : name);
        s_c.name_is_default = to_default;
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_PLAYER_NAME);
    }
    return err;
}

/* addr: NULL = leave, name: NULL = leave; clear_addr: remove the address. */
static esp_err_t set_speaker(const uint8_t *addr, bool clear_addr, const char *name)
{
    if (addr) {
        char txt[CFG_BDADDR_STR_LEN];
        uint8_t check[6];
        if (!cfg_bdaddr_parse(cfg_bdaddr_format(addr, txt), check)) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (name && !cfg_speaker_name_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    bool addr_change = addr ? (!s_c.spk_addr_set || memcmp(s_c.spk_addr, addr, 6) != 0)
                            : (clear_addr && s_c.spk_addr_set);
    bool name_change = name && strcmp(s_c.spk_name, name) != 0;
    if (!addr_change && !name_change) {
        cfg_port_unlock();
        return ESP_OK;
    }
    if (addr_change) {
        err = addr ? cfg_port_set_blob(NVS_SPK_ADDR, addr, 6) : cfg_port_erase_key(NVS_SPK_ADDR);
    }
    if (err == ESP_OK && name_change) {
        err = put_str(NVS_SPK_NAME, name);
    }
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        if (addr_change) {
            s_c.spk_addr_set = addr != NULL;
            if (addr) {
                memcpy(s_c.spk_addr, addr, 6);
            } else {
                memset(s_c.spk_addr, 0, 6);
            }
        }
        if (name_change) {
            strcpy(s_c.spk_name, name);
        }
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_SPEAKER);
    }
    return err;
}

esp_err_t cfg_set_speaker_addr(const uint8_t addr[6])
{
    return set_speaker(addr, addr == NULL, NULL);
}

esp_err_t cfg_set_speaker_name(const char *name)
{
    return set_speaker(NULL, false, name ? name : "");
}

esp_err_t cfg_set_speaker(const uint8_t addr[6], const char *name)
{
    return set_speaker(addr, addr == NULL, name ? name : "");
}

static esp_err_t set_u32(const char *nvs_key, uint32_t *field, uint32_t v, cfg_key_t key)
{
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (*field == v) {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = cfg_port_set_u32(nvs_key, v);
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        *field = v;
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(key);
    }
    return err;
}

esp_err_t cfg_set_codec(cfg_codec_t codec)
{
    if ((unsigned)codec > CFG_CODEC_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (s_c.codec == codec) {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = cfg_port_set_u32(NVS_CODEC, (uint32_t)codec);
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        s_c.codec = codec;
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_CODEC);
    }
    return err;
}

esp_err_t cfg_set_output_delay_ms(uint32_t ms)
{
    if (ms > CFG_OUTPUT_DELAY_MAX_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    return set_u32(NVS_DELAY, &s_c.delay_ms, ms, CFG_KEY_OUTPUT_DELAY);
}

esp_err_t cfg_set_ring_ms(uint32_t ms)
{
    if (ms < CFG_RING_MIN_MS || ms > CFG_RING_MAX_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    return set_u32(NVS_RING, &s_c.ring_ms, ms, CFG_KEY_RING);
}

esp_err_t cfg_set_volume(uint32_t volume)
{
    if (volume > CFG_VOLUME_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    return set_u32(NVS_VOLUME, &s_c.volume, volume, CFG_KEY_VOLUME);
}

esp_err_t cfg_set_transport(cfg_transport_t transport)
{
    if ((unsigned)transport > CFG_TRANSPORT_PCM) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (s_c.transport == transport) {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = cfg_port_set_u32(NVS_TRANSPORT, (uint32_t)transport);
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        s_c.transport = transport;
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_TRANSPORT);
    }
    return err;
}

esp_err_t cfg_set_sendspin_buf_kb(uint32_t kb)
{
    if (!sendspin_buf_valid(kb)) {
        return ESP_ERR_INVALID_ARG;
    }
    return set_u32(NVS_SS_BUF, &s_c.sendspin_buf_kb, kb, CFG_KEY_SENDSPIN_BUF);
}

static esp_err_t set_bool(const char *nvs_key, bool *field, bool on, cfg_key_t key)
{
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    if (*field == on) {
        cfg_port_unlock();
        return ESP_OK;
    }
    err = cfg_port_set_u32(nvs_key, on ? 1 : 0);
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        *field = on;
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(key);
    }
    return err;
}

esp_err_t cfg_set_sendspin_guest(bool on)
{
    return set_bool(NVS_SS_GUEST, &s_c.sendspin_guest, on, CFG_KEY_SENDSPIN_GUEST);
}

esp_err_t cfg_set_bt_afh_auto(bool on)
{
    return set_bool(NVS_BT_AFH, &s_c.bt_afh_auto, on, CFG_KEY_BT_AFH);
}

esp_err_t cfg_set_bt_master(bool on)
{
    return set_bool(NVS_BT_MASTER, &s_c.bt_master, on, CFG_KEY_BT_ROLE);
}

esp_err_t cfg_set_rate(uint32_t hz)
{
    if (!rate_valid(hz)) {
        return ESP_ERR_INVALID_ARG;
    }
    return set_u32(NVS_RATE, &s_c.rate, hz, CFG_KEY_RATE);
}

esp_err_t cfg_set_bits(uint32_t bits)
{
    if (!bits_valid(bits)) {
        return ESP_ERR_INVALID_ARG;
    }
    return set_u32(NVS_BITS, &s_c.bits, bits, CFG_KEY_BITS);
}

esp_err_t cfg_factory_reset(void)
{
    esp_err_t err = ready();
    if (err != ESP_OK) {
        return err;
    }
    cfg_port_lock();
    err = cfg_port_erase_all();
    if (err == ESP_OK) {
        err = cfg_port_commit();
    }
    if (err == ESP_OK) {
        set_defaults(&s_c);
    }
    cfg_port_unlock();
    if (err == ESP_OK) {
        notify(CFG_KEY_ALL);
    }
    return err;
}

/* ------------------------------------------------------------------------ */
/* Text interface */

typedef enum {
    K_SSID,
    K_PASS,
    K_NAME,
    K_HOSTNAME,
    K_SPK_ADDR,
    K_SPK_NAME,
    K_CODEC,
    K_DELAY,
    K_RING,
    K_VOLUME,
    K_TRANSPORT,
    K_SS_BUF,
    K_SS_GUEST,
    K_BT_AFH,
    K_BT_ROLE,
    K_RATE,
    K_BITS,
    K_COUNT
} text_key_t;

static const char *const s_key_names[K_COUNT] = {
    [K_SSID] = "wifi_ssid",
    [K_PASS] = "wifi_password",
    [K_NAME] = "name",
    [K_HOSTNAME] = "hostname",
    [K_SPK_ADDR] = "speaker_addr",
    [K_SPK_NAME] = "speaker_name",
    [K_CODEC] = "codec",
    [K_DELAY] = "delay",
    [K_RING] = "ring",
    [K_VOLUME] = "volume",
    [K_TRANSPORT] = "transport",
    [K_SS_BUF] = "sendspin_buf",
    [K_SS_GUEST] = "sendspin_guest",
    [K_BT_AFH] = "bt_afh",
    [K_BT_ROLE] = "bt_role",
    [K_RATE] = "rate",
    [K_BITS] = "bits",
};

const char *cfg_key_list(void)
{
    return "wifi_ssid wifi_password name speaker_addr speaker_name codec delay ring volume transport "
           "sendspin_buf sendspin_guest bt_afh bt_role rate bits";
}

static int find_key(const char *key)
{
    for (int i = 0; key && i < K_COUNT; ++i) {
        if (strcmp(key, s_key_names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

static void format_key(int k, char *out, size_t outlen)
{
    char buf[2 * CFG_SPEAKER_NAME_MAX + 3];
    const char *name = s_key_names[k];
    switch ((text_key_t)k) {
    case K_SSID: {
        char ssid[CFG_SSID_MAX];
        cfg_get_wifi(ssid, NULL);
        snprintf(out, outlen, "%s=%s", name, cfg_quote(ssid, buf, sizeof(buf)));
        break;
    }
    case K_PASS: {
        char pass[CFG_PASSWORD_MAX];
        cfg_get_wifi(NULL, pass);
        snprintf(out, outlen, "%s=%s", name, pass[0] ? "<set>" : "<none>");
        memset(pass, 0, sizeof(pass));
        break;
    }
    case K_NAME: {
        char v[CFG_PLAYER_NAME_MAX];
        cfg_get_player_name(v);
        snprintf(out, outlen, "%s=%s", name, cfg_quote(v, buf, sizeof(buf)));
        break;
    }
    case K_HOSTNAME: {
        char v[CFG_HOSTNAME_MAX];
        cfg_get_hostname(v);
        snprintf(out, outlen, "%s=%s", name, v);
        break;
    }
    case K_SPK_ADDR: {
        uint8_t a[6];
        char txt[CFG_BDADDR_STR_LEN];
        snprintf(out, outlen, "%s=%s", name,
                 cfg_get_speaker_addr(a) ? cfg_bdaddr_format(a, txt) : "<none>");
        break;
    }
    case K_SPK_NAME: {
        char v[CFG_SPEAKER_NAME_MAX];
        cfg_get_speaker_name(v);
        snprintf(out, outlen, "%s=%s", name, cfg_quote(v, buf, sizeof(buf)));
        break;
    }
    case K_CODEC:
        snprintf(out, outlen, "%s=%s", name, cfg_codec_name(cfg_get_codec()));
        break;
    case K_DELAY:
        snprintf(out, outlen, "%s=%lu", name, (unsigned long)cfg_get_output_delay_ms());
        break;
    case K_RING:
        snprintf(out, outlen, "%s=%lu", name, (unsigned long)cfg_get_ring_ms());
        break;
    case K_VOLUME:
        snprintf(out, outlen, "%s=%lu", name, (unsigned long)cfg_get_volume());
        break;
    case K_TRANSPORT:
        snprintf(out, outlen, "%s=%s", name, cfg_transport_name(cfg_get_transport()));
        break;
    case K_SS_BUF:
        snprintf(out, outlen, "%s=%lu", name, (unsigned long)cfg_get_sendspin_buf_kb());
        break;
    case K_SS_GUEST:
        snprintf(out, outlen, "%s=%s", name, cfg_get_sendspin_guest() ? "on" : "off");
        break;
    case K_BT_AFH:
        snprintf(out, outlen, "%s=%s", name, cfg_get_bt_afh_auto() ? "auto" : "off");
        break;
    case K_BT_ROLE:
        snprintf(out, outlen, "%s=%s", name, cfg_get_bt_master() ? "master" : "any");
        break;
    case K_RATE:
        snprintf(out, outlen, "%s=%lu", name, (unsigned long)cfg_get_rate());
        break;
    case K_BITS:
        snprintf(out, outlen, "%s=%lu", name, (unsigned long)cfg_get_bits());
        break;
    case K_COUNT:
        break;
    }
}

esp_err_t cfg_get_by_key(const char *key, char *out, size_t outlen)
{
    int k = find_key(key);
    if (k < 0) {
        if (outlen) {
            out[0] = '\0';
        }
        return ESP_ERR_NOT_FOUND;
    }
    format_key(k, out, outlen);
    return ESP_OK;
}

void cfg_format_all(char *out, size_t outlen)
{
    size_t used = 0;
    if (outlen == 0) {
        return;
    }
    out[0] = '\0';
    for (int k = 0; k < K_COUNT && used + 1 < outlen; ++k) {
        if (k > 0) {
            out[used++] = ' ';
            out[used] = '\0';
        }
        format_key(k, out + used, outlen - used);
        used += strlen(out + used);
    }
}

static esp_err_t fail(char *msg, size_t msglen, esp_err_t err, const char *reason)
{
    if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_NOT_FOUND) {
        snprintf(msg, msglen, "%s", reason);
    } else {
        snprintf(msg, msglen, "storage error: %s", cfg_port_err_name(err));
    }
    return err;
}

esp_err_t cfg_set_by_key(const char *key, const char *value, char *msg, size_t msglen)
{
    char dummy[1];
    if (msg == NULL || msglen == 0) {
        msg = dummy;
        msglen = sizeof(dummy);
    }
    int k = find_key(key);
    if (k < 0 || k == K_HOSTNAME) {
        return fail(msg, msglen, ESP_ERR_NOT_FOUND,
                    k == K_HOSTNAME ? "hostname is derived from name and cannot be set"
                                    : "unknown key");
    }
    if (value == NULL) {
        value = "";
    }
    esp_err_t err = ESP_OK;
    const char *reason = "invalid value";
    uint32_t v;
    switch ((text_key_t)k) {
    case K_SSID:
        if (value[0] == '\0') {
            err = cfg_clear_wifi();
        } else {
            char pass[CFG_PASSWORD_MAX];
            cfg_get_wifi(NULL, pass);
            err = cfg_set_wifi(value, pass);
            memset(pass, 0, sizeof(pass));
            reason = "SSID must be 1..32 bytes without control characters";
        }
        break;
    case K_PASS: {
        char ssid[CFG_SSID_MAX];
        if (!cfg_get_wifi(ssid, NULL)) {
            err = ESP_ERR_INVALID_ARG;
            reason = "set wifi_ssid first (or use: wifi <ssid> <password>)";
        } else {
            err = cfg_set_wifi(ssid, value);
            reason = "password must be empty, 8..63 printable ASCII characters or 64 hex digits";
        }
        break;
    }
    case K_NAME:
        err = cfg_set_player_name(value);
        reason = "name must be 1..63 bytes, no control characters, no leading/trailing space";
        break;
    case K_SPK_ADDR:
        if (value[0] == '\0') {
            err = cfg_set_speaker_addr(NULL);
        } else {
            uint8_t a[6];
            err = cfg_bdaddr_parse(value, a) ? cfg_set_speaker_addr(a) : ESP_ERR_INVALID_ARG;
            reason = "speaker_addr must look like aa:bb:cc:dd:ee:ff";
        }
        break;
    case K_SPK_NAME:
        err = cfg_set_speaker_name(value);
        reason = "speaker_name must be at most 248 bytes without control characters";
        break;
    case K_CODEC: {
        cfg_codec_t c;
        err = cfg_codec_parse(value, &c) ? cfg_set_codec(c) : ESP_ERR_INVALID_ARG;
        reason = "codec must be auto, aptxhd, aptx or sbc";
        break;
    }
    case K_DELAY:
        err = cfg_parse_uint(value, CFG_OUTPUT_DELAY_MIN_MS, CFG_OUTPUT_DELAY_MAX_MS, &v)
                  ? cfg_set_output_delay_ms(v) : ESP_ERR_INVALID_ARG;
        reason = "delay must be an integer 0..5000 (ms)";
        break;
    case K_RING:
        err = cfg_parse_uint(value, CFG_RING_MIN_MS, CFG_RING_MAX_MS, &v)
                  ? cfg_set_ring_ms(v) : ESP_ERR_INVALID_ARG;
        reason = "ring must be an integer 50..2000 (ms)";
        break;
    case K_VOLUME:
        err = cfg_parse_uint(value, 0, CFG_VOLUME_MAX, &v) ? cfg_set_volume(v) : ESP_ERR_INVALID_ARG;
        reason = "volume must be an integer 0..100";
        break;
    case K_TRANSPORT: {
        cfg_transport_t t;
        err = cfg_transport_parse(value, &t) ? cfg_set_transport(t) : ESP_ERR_INVALID_ARG;
        reason = "transport must be auto, flac or pcm";
        break;
    }
    case K_SS_BUF:
        err = cfg_parse_uint(value, 0, CFG_SENDSPIN_BUF_MAX_KB, &v) ? cfg_set_sendspin_buf_kb(v)
                                                                   : ESP_ERR_INVALID_ARG;
        reason = "sendspin_buf must be 0 (sized for the board) or an integer 16..4096 (KiB)";
        break;
    case K_SS_GUEST: {
        bool on;
        err = cfg_parse_bool(value, &on) ? cfg_set_sendspin_guest(on) : ESP_ERR_INVALID_ARG;
        reason = "sendspin_guest must be on or off";
        break;
    }
    case K_BT_AFH:
        if (strcasecmp(value, "auto") == 0 || strcasecmp(value, "off") == 0) {
            err = cfg_set_bt_afh_auto(strcasecmp(value, "auto") == 0);
        } else {
            err = ESP_ERR_INVALID_ARG;
        }
        reason = "bt_afh must be auto or off";
        break;
    case K_BT_ROLE:
        if (strcasecmp(value, "master") == 0 || strcasecmp(value, "any") == 0) {
            err = cfg_set_bt_master(strcasecmp(value, "master") == 0);
        } else {
            err = ESP_ERR_INVALID_ARG;
        }
        reason = "bt_role must be master or any";
        break;
    case K_RATE:
        err = cfg_parse_uint(value, CFG_RATE_44K, CFG_RATE_48K, &v) ? cfg_set_rate(v) : ESP_ERR_INVALID_ARG;
        reason = "rate must be 44100 or 48000";
        break;
    case K_BITS:
        err = cfg_parse_uint(value, 16, 24, &v) ? cfg_set_bits(v) : ESP_ERR_INVALID_ARG;
        reason = "bits must be 16 or 24";
        break;
    case K_HOSTNAME:
    case K_COUNT:
        break;
    }
    if (err != ESP_OK) {
        return fail(msg, msglen, err, reason);
    }
    format_key(k, msg, msglen);
    return ESP_OK;
}
