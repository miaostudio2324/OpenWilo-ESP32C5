#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi.h"

typedef struct {
    uint8_t width_mhz;
    uint8_t center_count;
    uint16_t centers_mhz[2];
} wifi_channel_info_t;

// The caller owns *records. An empty scan returns a NULL pointer and zero records.
esp_err_t wifi_scan_collect(wifi_ap_record_t **records, uint16_t *count);
wifi_channel_info_t wifi_scan_channel_info(const wifi_ap_record_t *ap);
size_t wifi_scan_ssid_length(const wifi_ap_record_t *ap);
bool wifi_scan_acquire_radio(uint32_t timeout_ms);
void wifi_scan_release_radio(void);
