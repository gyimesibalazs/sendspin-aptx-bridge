/* Wi-Fi station bring-up; see include/cfg_wifi.h. */

#include "cfg_wifi.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#include "cfg_console.h"
#include "cfg_settings.h"

static const char *TAG = "cfg_wifi";

#define RETRY_FIRST_MS   1000
#define RETRY_MAX_MS     60000
/* Delay between dropping the old association and connecting with new
 * credentials, so the disconnect event of the old link arrives first. */
#define RECONFIG_DELAY_MS 500

/* With Bluetooth under software coexistence the radio is time-shared and
 * Wi-Fi must use modem sleep; switching power save off is not done then. */
#if CONFIG_BT_ENABLED && CONFIG_ESP_COEX_SW_COEXIST_ENABLE
#define PS_OFF_ALLOWED 0
#else
#define PS_OFF_ALLOWED 1
#endif

typedef struct {
    wifi_state_cb_t cb;
    void *ctx;
} state_cb_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static state_cb_t s_cbs[WIFI_MAX_STATE_CBS];

static bool s_started;              /* wifi_start_sta() done */
static volatile bool s_sta_started; /* WIFI_EVENT_STA_START seen */
static volatile bool s_configured;  /* an SSID is applied to the driver */
static volatile bool s_ready;
static volatile bool s_high_perf;
static volatile wifi_ps_type_t s_ps = WIFI_PS_MIN_MODEM;
static volatile uint32_t s_ip;      /* network byte order */
static volatile uint32_t s_disconnects;
static volatile uint8_t s_last_reason;
static uint32_t s_next_delay_ms = RETRY_FIRST_MS;

static esp_netif_t *s_netif;
static esp_timer_handle_t s_retry_timer;

/* ------------------------------------------------------------------------ */

static void notify(bool up)
{
    state_cb_t copy[WIFI_MAX_STATE_CBS];
    taskENTER_CRITICAL(&s_mux);
    memcpy(copy, s_cbs, sizeof(copy));
    taskEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < WIFI_MAX_STATE_CBS; ++i) {
        if (copy[i].cb) {
            copy[i].cb(up, copy[i].ctx);
        }
    }
}

esp_err_t wifi_register_state_cb(wifi_state_cb_t cb, void *ctx)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < WIFI_MAX_STATE_CBS; ++i) {
        if (s_cbs[i].cb == NULL) {
            s_cbs[i].cb = cb;
            s_cbs[i].ctx = ctx;
            err = ESP_OK;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
    return err;
}

static void apply_ps(void)
{
    wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
#if PS_OFF_ALLOWED
    if (s_high_perf) {
        ps = WIFI_PS_NONE;
    }
#endif
    esp_err_t err = esp_wifi_set_ps(ps);
    if (err == ESP_OK) {
        s_ps = ps;
    } else {
        ESP_LOGW(TAG, "set power save %d: %s", (int)ps, esp_err_to_name(err));
    }
}

esp_err_t wifi_set_high_performance(bool on)
{
    s_high_perf = on;
    if (!s_started) {
        return ESP_OK;
    }
    apply_ps();
    return ESP_OK;
}

bool wifi_is_ready(void)
{
    return s_ready;
}

/* Arms the reconnect timer unless it is already armed. */
static void schedule_connect(uint32_t delay_ms)
{
    if (!s_configured || esp_timer_is_active(s_retry_timer)) {
        return;
    }
    esp_timer_start_once(s_retry_timer, (uint64_t)delay_ms * 1000);
}

static void schedule_retry(void)
{
    uint32_t delay = s_next_delay_ms;
    s_next_delay_ms = delay * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : delay * 2;
    if (s_configured && !esp_timer_is_active(s_retry_timer)) {
        ESP_LOGI(TAG, "reconnecting in %lu ms", (unsigned long)delay);
    }
    schedule_connect(delay);
}

static void on_retry_timer(void *arg)
{
    if (!s_configured) {
        return;
    }
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        /* No disconnect event follows a refused request: keep retrying. */
        ESP_LOGW(TAG, "connect: %s", esp_err_to_name(err));
        schedule_retry();
    }
}

static void apply_hostname(void)
{
    char host[CFG_HOSTNAME_MAX];
    cfg_get_hostname(host);
    esp_err_t err = esp_netif_set_hostname(s_netif, host);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "hostname '%s': %s", host, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "hostname %s", host);
    }
}

/* Loads the credentials into the driver. With reconnect set, drops the
 * current association and connects with the new ones. */
static void apply_credentials(bool reconnect)
{
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    char ssid[CFG_SSID_MAX];
    char pass[CFG_PASSWORD_MAX];
    bool configured = cfg_get_wifi(ssid, pass);

    memcpy(wc.sta.ssid, ssid, strlen(ssid));
    memcpy(wc.sta.password, pass, strlen(pass));
    /* WPA2 or better when a password is set; WPA3-SAE with either PWE
     * method. Scan timing stays at its defaults, which the coexistence
     * scheduler expects while Bluetooth is active.
     *
     * Where several access points carry the network, connect to the
     * strongest: the default fast scan takes the first one it finds on the
     * lowest channel, which may be far weaker. A weak link transmits at a
     * low rate and retries often, so the same audio stream takes many times
     * the air time, which the Bluetooth audio link sharing the radio loses.
     * The full scan runs only when (re)connecting. */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wc.sta.pmf_cfg.required = false;
    memset(pass, 0, sizeof(pass));

    esp_timer_stop(s_retry_timer);
    s_next_delay_ms = RETRY_FIRST_MS;
    s_configured = false;
    if (reconnect && s_sta_started) {
        esp_wifi_disconnect();
    }
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    memset(&wc, 0, sizeof(wc));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set config: %s", esp_err_to_name(err));
        return;
    }
    s_configured = configured;
    if (!configured) {
        ESP_LOGW(TAG, "no Wi-Fi credentials stored; set them on the console: wifi <ssid> <password>");
        return;
    }
    ESP_LOGI(TAG, "network \"%s\"", ssid);
    if (reconnect && s_sta_started) {
        schedule_connect(RECONFIG_DELAY_MS);
    }
}

static void on_cfg_change(cfg_key_t key, void *ctx)
{
    if (key == CFG_KEY_WIFI || key == CFG_KEY_ALL) {
        apply_credentials(true);
    }
    if (key == CFG_KEY_PLAYER_NAME || key == CFG_KEY_ALL) {
        apply_hostname();
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_START:
        s_sta_started = true;
        apply_ps();
        if (s_configured) {
            on_retry_timer(NULL);
        }
        break;
    case WIFI_EVENT_STA_STOP:
        s_sta_started = false;
        break;
    case WIFI_EVENT_STA_CONNECTED: {
        const wifi_event_sta_connected_t *e = data;
        ESP_LOGI(TAG, "associated, channel %u", e->channel);
        break;
    }
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *e = data;
        bool was_ready = s_ready;
        s_ready = false;
        s_ip = 0;
        s_disconnects++;
        s_last_reason = e->reason;
        ESP_LOGW(TAG, "disconnected, reason %u, rssi %d", e->reason, e->rssi);
        if (was_ready) {
            notify(false);
        }
        schedule_retry();
        break;
    }
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        s_ip = e->ip_info.ip.addr;
        s_next_delay_ms = RETRY_FIRST_MS;
        s_ready = true;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        notify(true);
    } else if (id == IP_EVENT_STA_LOST_IP) {
        bool was_ready = s_ready;
        s_ready = false;
        s_ip = 0;
        if (was_ready) {
            notify(false);
        }
    }
}

void wifi_get_link_info(wifi_link_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->ready = s_ready;
    out->configured = s_configured;
    out->ip = s_ip;
    out->reconnects = s_disconnects;
    out->last_reason = s_last_reason;
    if (s_ready) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->rssi = ap.rssi;
            out->channel = ap.primary;
        }
    }
}

static void status_fn(char *buf, size_t len, void *ctx)
{
    wifi_link_info_t li;
    wifi_get_link_info(&li);
    const char *ps = s_ps == WIFI_PS_NONE ? "none" : s_ps == WIFI_PS_MAX_MODEM ? "max_modem" : "min_modem";
    if (!li.configured) {
        snprintf(buf, len, "wifi=unconfigured");
    } else if (li.ready) {
        esp_ip4_addr_t ip = { .addr = li.ip };
        snprintf(buf, len, "wifi=up ip=" IPSTR " rssi=%d ch=%u ps=%s disconnects=%lu",
                 IP2STR(&ip), li.rssi, li.channel, ps, (unsigned long)li.reconnects);
    } else {
        snprintf(buf, len, "wifi=down last_reason=%u disconnects=%lu",
                 li.last_reason, (unsigned long)li.reconnects);
    }
}

esp_err_t wifi_start_sta(void)
{
    if (s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "netif init: %s", esp_err_to_name(err));
        return err;
    }
    s_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (s_netif == NULL) {
        s_netif = esp_netif_create_default_wifi_sta();
    }
    if (s_netif == NULL) {
        return ESP_FAIL;
    }

    wifi_init_config_t wic = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&wic);
    bool reused = err == ESP_ERR_INVALID_STATE;
    if (reused) {
        ESP_LOGW(TAG, "Wi-Fi driver already initialised, reusing it");
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi setup: %s", esp_err_to_name(err));
        return err;
    }

    const esp_timer_create_args_t targs = {
        .callback = on_retry_timer,
        .name = "wifi_retry",
    };
    err = esp_timer_create(&targs, &s_retry_timer);
    if (err == ESP_OK) {
        err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_ip_event, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "event setup: %s", esp_err_to_name(err));
        return err;
    }

    apply_hostname();
    apply_credentials(false);
    cfg_on_change(on_cfg_change, NULL);
    cfg_status_register(status_fn, NULL);
    s_started = true;

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi start: %s", esp_err_to_name(err));
        return err;
    }
    if (reused && !s_sta_started) {
        /* A driver started earlier sends no second STA_START. */
        s_sta_started = true;
        if (s_configured) {
            on_retry_timer(NULL);
        }
    }
    /* Also applied at STA_START; set here so the mode is right from the
     * first association even if the driver was started before. */
    apply_ps();
#if !PS_OFF_ALLOWED
    ESP_LOGI(TAG, "power save: modem sleep (required with Bluetooth coexistence)");
#endif
    return ESP_OK;
}
