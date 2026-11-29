#pragma once

#include "esp_err.h"

esp_err_t web_scan_configure_ap(void);
esp_err_t web_scan_start(void);
void web_scan_print_access(void);
