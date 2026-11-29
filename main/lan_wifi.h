#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    const char *state;
    const char *error;
    char ip[16];
    bool mdns_ready;
} lan_wifi_status_t;

esp_err_t lan_wifi_prepare(void);
esp_err_t lan_wifi_start(void);
esp_err_t lan_wifi_join(const uint8_t *ssid, size_t ssid_length,
                        const uint8_t *password, size_t password_length);
esp_err_t lan_wifi_forget(void);
void lan_wifi_status(lan_wifi_status_t *status);
const char *lan_wifi_hostname(void);
