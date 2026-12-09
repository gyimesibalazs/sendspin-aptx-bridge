#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * Start Wi-Fi in station mode without credentials and, if `scanning`, scan
 * periodically so the radio and the coexistence scheduler are exercised.
 * Replaced by the real Wi-Fi bring-up (components/config) later.
 */
esp_err_t boot_wifi_start(bool scanning);

/* Switch the periodic scan on or off at run time. */
void boot_wifi_set_scanning(bool on);

/* True between the start of a scan and its completion event. */
bool boot_wifi_scan_active(void);

/* Scans started since boot. */
uint32_t boot_wifi_scan_count(void);
