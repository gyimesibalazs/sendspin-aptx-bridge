#include "mem_report.h"

#include <inttypes.h>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* The firmware is sized for a board with PSRAM: the network player's
 * buffers do not fit next to Wi-Fi and Bluetooth Classic in internal RAM.
 * An image built without PSRAM support would fail at run time in ways that
 * are hard to trace back, so it is not built at all. */
#if !CONFIG_SPIRAM
#error "This firmware requires PSRAM (CONFIG_SPIRAM); build it with the repository's sdkconfig defaults."
#endif

static const char *TAG = "mem";

void mem_report_boot_info(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    ESP_LOGI(TAG, "chip rev v%d.%d, %d cores, flash %" PRIu32 " KB",
             chip.revision / 100, chip.revision % 100, chip.cores, flash / 1024);
    if (esp_psram_is_initialized()) {
        ESP_LOGI(TAG, "PSRAM %u KB", (unsigned)(esp_psram_get_size() / 1024));
    }
}

void mem_report_require_psram(void)
{
    if (esp_psram_is_initialized() && heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0) {
        return;
    }
    /* Running on would only fail later, at the first large allocation, with
     * the radios already up and a far less obvious error. Stay here instead
     * and keep repeating the reason, so a monitor attached later sees it. */
    for (;;) {
        ESP_LOGE(TAG, "No usable PSRAM found. This firmware needs an ESP32 board with PSRAM "
                      "(for example an ESP32-WROVER module); it does not start without it.");
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

void mem_report_log(const char *stage)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "[%s] internal free %u min %u largest %u | psram free %u", stage,
             (unsigned)heap_caps_get_free_size(caps), (unsigned)heap_caps_get_minimum_free_size(caps),
             (unsigned)heap_caps_get_largest_free_block(caps), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void report_task(void *arg)
{
    const TickType_t period = pdMS_TO_TICKS((uint32_t)(uintptr_t)arg);
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, period);
        mem_report_log("run");
    }
}

void mem_report_start(uint32_t period_ms)
{
    xTaskCreatePinnedToCore(report_task, "mem_report", 3072, (void *)(uintptr_t)period_ms,
                            tskIDLE_PRIORITY + 1, NULL, 0);
}
