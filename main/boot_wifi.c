#include "boot_wifi.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"

static const char *TAG = "boot_wifi";

#define SCAN_INTERVAL_US (30 * 1000 * 1000)

static esp_timer_handle_t s_scan_timer;
static volatile bool s_scanning = true;
static volatile bool s_scan_active;
static volatile uint32_t s_scans;

static void start_scan(void *arg)
{
    (void)arg;
    if (!s_scanning) {
        return;
    }
    /* marked before the call: the radio is already busy with the scan
     * before esp_wifi_scan_start() returns */
    s_scan_active = true;
    s_scans++;
    ESP_LOGI(TAG, "scan start");
    esp_err_t err = esp_wifi_scan_start(NULL, false);
    ESP_LOGI(TAG, "scan started: %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        s_scan_active = false;
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == WIFI_EVENT_STA_START) {
        start_scan(NULL);
    } else if (id == WIFI_EVENT_SCAN_DONE) {
        uint16_t n = 0;
        esp_wifi_scan_get_ap_num(&n);
        /* Free the result list; it is held in heap until read or cleared. */
        esp_wifi_clear_ap_list();
        s_scan_active = false;
        ESP_LOGI(TAG, "scan done: %u access points", n);
        if (s_scanning) {
            esp_timer_start_once(s_scan_timer, SCAN_INTERVAL_US);
        }
    }
    (void)data;
}

bool boot_wifi_scan_active(void)
{
    return s_scan_active;
}

uint32_t boot_wifi_scan_count(void)
{
    return s_scans;
}

void boot_wifi_set_scanning(bool on)
{
    bool was = s_scanning;
    s_scanning = on;
    ESP_LOGI(TAG, "periodic scanning %s", on ? "on" : "off");
    if (on && !was && s_scan_timer != NULL) {
        esp_timer_stop(s_scan_timer);
        esp_timer_start_once(s_scan_timer, 1000);
    }
}

esp_err_t boot_wifi_start(bool scanning)
{
    s_scanning = scanning;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));

    const esp_timer_create_args_t targs = { .callback = start_scan, .name = "wifi_scan" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_scan_timer));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    return esp_wifi_start();
}
