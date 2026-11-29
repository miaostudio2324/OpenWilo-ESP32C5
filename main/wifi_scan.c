#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "lan_wifi.h"
#include "web_scan.h"
#include "wifi_scan.h"

static SemaphoreHandle_t scan_lock;

static unsigned channel_frequency_mhz(int channel, bool is_2g)
{
    if (is_2g) {
        if (channel == 14) {
            return 2484;
        }
        return channel >= 1 && channel <= 13 ? 2407 + 5 * channel : 0;
    }
    return channel >= 36 && channel <= 177 ? 5000 + 5 * channel : 0;
}

static int center_channel_160_mhz(int primary)
{
    // Global operating class 129. Some scan records report the 80 MHz segment center.
    static const int centers[] = {50, 114, 163};
    for (size_t i = 0; i < sizeof(centers) / sizeof(centers[0]); ++i) {
        int offset = primary - (centers[i] - 14);
        if (offset >= 0 && offset <= 28 && offset % 4 == 0) {
            return centers[i];
        }
    }
    return 0;
}

wifi_channel_info_t wifi_scan_channel_info(const wifi_ap_record_t *ap)
{
    wifi_channel_info_t info = {0};
    int center_channel = 0;
    switch (ap->bandwidth) {
    case WIFI_BW20:
        info.width_mhz = 20;
        center_channel = ap->primary;
        break;
    case WIFI_BW40:
        info.width_mhz = 40;
        if (ap->second == WIFI_SECOND_CHAN_ABOVE) {
            center_channel = ap->primary + 2;
        } else if (ap->second == WIFI_SECOND_CHAN_BELOW) {
            center_channel = ap->primary - 2;
        }
        break;
    case WIFI_BW80:
    case WIFI_BW80_BW80:
        info.width_mhz = 80;
        center_channel = ap->vht_ch_freq1;
        break;
    case WIFI_BW160:
        info.width_mhz = 160;
        center_channel = center_channel_160_mhz(ap->primary);
        break;
    default:
        return info;
    }

    const bool is_2g = ap->primary <= 14;
    info.center_count = 1;
    info.centers_mhz[0] = channel_frequency_mhz(center_channel, is_2g);
    if (ap->bandwidth == WIFI_BW80_BW80) {
        info.center_count = 2;
        info.centers_mhz[1] = channel_frequency_mhz(ap->vht_ch_freq2, is_2g);
    }
    return info;
}

size_t wifi_scan_ssid_length(const wifi_ap_record_t *ap)
{
    return strnlen((const char *)ap->ssid, sizeof(ap->ssid) - 1);
}

static void print_ap(const wifi_ap_record_t *ap)
{
    static const char hex[] = "0123456789abcdef";
    char ssid_hex[2 * sizeof(ap->ssid) + 1];
    size_t len = wifi_scan_ssid_length(ap);

    for (size_t i = 0; i < len; ++i) {
        ssid_hex[2 * i] = hex[ap->ssid[i] >> 4];
        ssid_hex[2 * i + 1] = hex[ap->ssid[i] & 0x0f];
    }
    ssid_hex[2 * len] = '\0';

    char bssid[18];
    snprintf(bssid, sizeof(bssid), "%02x:%02x:%02x:%02x:%02x:%02x",
             ap->bssid[0], ap->bssid[1], ap->bssid[2],
             ap->bssid[3], ap->bssid[4], ap->bssid[5]);
    bool is_2g = ap->primary <= 14;
    printf("AP|%s|%u|%d|%s|%s\n", is_2g ? "2.4" : "5", ap->primary, ap->rssi, bssid, ssid_hex);
    const wifi_channel_info_t info = wifi_scan_channel_info(ap);
    if (info.center_count == 2) {
        printf("WIDTH|%s|%u|%u|%u|%u\n", bssid, ap->primary, info.width_mhz,
               info.centers_mhz[0], info.centers_mhz[1]);
    } else if (info.center_count == 1) {
        printf("WIDTH|%s|%u|%u|%u\n", bssid, ap->primary, info.width_mhz, info.centers_mhz[0]);
    }
}

bool wifi_scan_acquire_radio(uint32_t timeout_ms)
{
    return xSemaphoreTake(scan_lock, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void wifi_scan_release_radio(void)
{
    xSemaphoreGive(scan_lock);
}

static esp_err_t scan_channels(const wifi_scan_config_t *config, wifi_ap_record_t **records,
                               uint16_t *count)
{
    *records = NULL;
    *count = 0;

    esp_err_t err = esp_wifi_scan_start(config, true);
    if (err != ESP_OK) {
        if (err == ESP_ERR_WIFI_TIMEOUT) {
            const esp_err_t stop_err = esp_wifi_scan_stop();
            if (stop_err != ESP_OK) {
                ESP_LOGW("wifi_scan", "Stopping timed-out scan: %s", esp_err_to_name(stop_err));
            }
            esp_wifi_clear_ap_list();
        }
        return err;
    }

    err = esp_wifi_scan_get_ap_num(count);
    if (err == ESP_OK && *count != 0) {
        *records = malloc((size_t)*count * sizeof(**records));
        if (*records == NULL) {
            err = ESP_ERR_NO_MEM;
        } else {
            err = esp_wifi_scan_get_ap_records(count, *records);
        }
    }
    if (err != ESP_OK) {
        free(*records);
        *records = NULL;
        *count = 0;
    }
    if (*count == 0) {
        esp_wifi_clear_ap_list();
    }
    return err;
}

static void add_missing_aps(wifi_ap_record_t **records, uint16_t *count,
                            const wifi_ap_record_t *extra, uint16_t extra_count)
{
    const size_t capacity = (size_t)*count + extra_count;
    if (extra_count == 0 || capacity > UINT16_MAX) {
        return;
    }
    wifi_ap_record_t *merged = realloc(*records, capacity * sizeof(*merged));
    if (merged == NULL) {
        ESP_LOGW("wifi_scan", "No memory for additional access points");
        return;
    }
    *records = merged;
    for (uint16_t i = 0; i < extra_count; ++i) {
        if (extra[i].primary > 14) {
            continue;
        }
        uint16_t j = 0;
        while (j < *count && (merged[j].primary > 14 ||
            memcmp(merged[j].bssid, extra[i].bssid, sizeof(extra[i].bssid)) != 0)) {
            ++j;
        }
        if (j == *count) {
            merged[(*count)++] = extra[i];
        } else if (merged[j].ssid[0] == 0 && extra[i].ssid[0] != 0) {
            merged[j] = extra[i];
        }
    }
}

esp_err_t wifi_scan_collect(wifi_ap_record_t **records, uint16_t *count)
{
    wifi_scan_config_t config = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_PASSIVE,
        .scan_time.passive = 200,
        .coex_background_scan = true,
    };
    *records = NULL;
    *count = 0;
    if (!wifi_scan_acquire_radio(15000)) {
        return ESP_ERR_TIMEOUT;
    }

    const esp_err_t err = scan_channels(&config, records, count);
    wifi_ap_record_t *extra = NULL;
    uint16_t extra_count = 0;
    if (err == ESP_OK) {
        // Listen again on crowded 2.4 GHz channels. The driver applies the country limits.
        config.channel_bitmap.ghz_2_channels = (WIFI_CHANNEL_14 << 1) - WIFI_CHANNEL_1;
        // ESP-IDF 5.5.4 treats an empty 5 GHz bitmap as all channels.
        config.channel_bitmap.ghz_5_channels = WIFI_CHANNEL_36;
        config.scan_time.passive = 180;
        const esp_err_t extra_err = scan_channels(&config, &extra, &extra_count);
        if (extra_err != ESP_OK) {
            ESP_LOGW("wifi_scan", "Supplemental 2.4 GHz scan: %s", esp_err_to_name(extra_err));
        }
    }
    wifi_scan_release_radio();
    add_missing_aps(records, count, extra, extra_count);
    free(extra);
    return err;
}

static esp_err_t scan_all_channels(void)
{
    wifi_ap_record_t *records;
    uint16_t count;
    printf("SCAN|BEGIN|%s\n", CONFIG_WIFI_SCAN_COUNTRY_CODE);
    const esp_err_t err = wifi_scan_collect(&records, &count);
    if (err != ESP_OK) {
        return err;
    }

    for (uint16_t i = 0; i < count; ++i) {
        print_ap(&records[i]);
    }
    free(records);
    printf("SCAN|END|%u\n", count);
    return ESP_OK;
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t usb = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    usb_serial_jtag_vfs_use_driver();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(web_scan_configure_ap());
    ESP_ERROR_CHECK(lan_wifi_prepare());
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_country_code(CONFIG_WIFI_SCAN_COUNTRY_CODE, false));
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));

    scan_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(scan_lock != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(web_scan_start());
    ESP_ERROR_CHECK(lan_wifi_start());
    web_scan_print_access();
    puts("READY|ESP32-C5|scan");
    char command[16];
    size_t len = 0;
    bool too_long = false;

    while (true) {
        int ch = getchar();
        if (ch == EOF) {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            command[len] = '\0';
            if (!too_long && len == 4 && memcmp(command, "scan", 4) == 0) {
                esp_err_t err = scan_all_channels();
                if (err != ESP_OK) {
                    printf("SCAN|ERROR|%s\n", esp_err_to_name(err));
                }
            } else if (!too_long && len == 3 && memcmp(command, "web", 3) == 0) {
                web_scan_print_access();
            } else if (len != 0) {
                puts("COMMAND|ERROR|send scan or web");
            }
            len = 0;
            too_long = false;
        } else if (len < sizeof(command) - 1) {
            command[len++] = (char)ch;
        } else {
            too_long = true;
        }
    }
}
