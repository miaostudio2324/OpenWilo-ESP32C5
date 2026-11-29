#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lan_wifi.h"
#include "mdns.h"
#include "nvs.h"
#include "wifi_scan.h"

static const char *TAG = "lan_wifi";

typedef struct {
    uint8_t ssid[32];
    uint8_t password[64];
} credentials_t;

typedef enum { JOIN_REQUEST, FORGET_REQUEST, GOT_ADDRESS, LOST_ADDRESS, DISCONNECTED } message_kind_t;

typedef struct {
    message_kind_t kind;
    esp_netif_ip_info_t ip;
    uint8_t reason;
} message_t;

static esp_netif_t *sta_netif;
static QueueHandle_t messages;
static SemaphoreHandle_t lock;
static credentials_t pending;
static lan_wifi_status_t current = { .state = "unconfigured", .error = "" };
static bool joining;
static char hostname[24];

static void set_status(const char *state, const char *error, const esp_ip4_addr_t *ip)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    current.state = state;
    current.error = error;
    if (ip != NULL) {
        snprintf(current.ip, sizeof(current.ip), IPSTR, IP2STR(ip));
    } else {
        current.ip[0] = '\0';
    }
    xSemaphoreGive(lock);
}

static void on_link_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    message_t message = {0};
    if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_LOST_IP) {
            message.kind = LOST_ADDRESS;
        } else {
            const ip_event_got_ip_t *event = data;
            if (event->esp_netif != sta_netif) {
                return;
            }
            message.kind = GOT_ADDRESS;
            message.ip = event->ip_info;
        }
    } else {
        const wifi_event_sta_disconnected_t *event = data;
        message.kind = DISCONNECTED;
        message.reason = event->reason;
    }
    if (xQueueSend(messages, &message, 0) != pdPASS) {
        ESP_LOGW(TAG, "Link event queue full");
    }
}

static esp_err_t save_credentials(const credentials_t *credentials)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("openwilo_lan", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, "credentials", credentials, sizeof(*credentials));
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    return err;
}

static esp_err_t erase_credentials(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("openwilo_lan", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_erase_key(nvs, "credentials");
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    return err;
}

static bool read_credentials(credentials_t *credentials)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("openwilo_lan", NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        return false;
    }
    size_t size = sizeof(*credentials);
    err = nvs_get_blob(nvs, "credentials", credentials, &size);
    nvs_close(nvs);
    return err == ESP_OK && size == sizeof(*credentials) && credentials->ssid[0] != 0;
}

static bool overlaps_hotspot(const esp_netif_ip_info_t *sta)
{
    esp_netif_ip_info_t ap;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (netif == NULL || esp_netif_get_ip_info(netif, &ap) != ESP_OK) {
        return false;
    }
    return (sta->ip.addr & ap.netmask.addr) == (ap.ip.addr & ap.netmask.addr) ||
           (sta->ip.addr & sta->netmask.addr) == (ap.ip.addr & sta->netmask.addr);
}

static const char *disconnect_error(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
        return "no_ap";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "auth";
    default:
        return "link";
    }
}

static void publish_address(const esp_netif_ip_info_t *ip, const char *error)
{
    set_status("connected", error, &ip->ip);
    printf("LAN|http://" IPSTR "/|http://%s.local/\n", IP2STR(&ip->ip), hostname);
}

static const char *connect_saved_or_pending(const credentials_t *credentials, esp_netif_ip_info_t *ip)
{
    if (!wifi_scan_acquire_radio(20000)) {
        return "busy";
    }

    // Disconnect a previous association before applying a new STA configuration.
    wifi_ap_record_t old_ap;
    if (esp_wifi_sta_get_ap_info(&old_ap) == ESP_OK && esp_wifi_disconnect() == ESP_OK) {
        message_t message;
        const TickType_t started = xTaskGetTickCount();
        const TickType_t limit = pdMS_TO_TICKS(1500);
        TickType_t elapsed;
        while ((elapsed = xTaskGetTickCount() - started) < limit &&
               xQueueReceive(messages, &message, limit - elapsed) == pdPASS) {
            if (message.kind == DISCONNECTED) {
                break;
            }
        }
    }
    message_t message;
    while (xQueueReceive(messages, &message, 0) == pdPASS) {
        // No new join can be submitted while this connection attempt owns the radio.
    }
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, credentials->ssid, sizeof(config.sta.ssid));
    memcpy(config.sta.password, credentials->password, sizeof(config.sta.password));
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.pmf_cfg.capable = true;

    const char *error = "link";
    if (esp_wifi_set_config(WIFI_IF_STA, &config) == ESP_OK && esp_wifi_connect() == ESP_OK) {
        error = "timeout";
        const TickType_t started = xTaskGetTickCount();
        const TickType_t limit = pdMS_TO_TICKS(18000);
        TickType_t elapsed;
        while ((elapsed = xTaskGetTickCount() - started) < limit &&
               xQueueReceive(messages, &message, limit - elapsed) == pdPASS) {
            if (message.kind == GOT_ADDRESS) {
                *ip = message.ip;
                error = overlaps_hotspot(ip) ? "subnet_conflict" : "";
                break;
            }
            if (message.kind == DISCONNECTED && message.reason != WIFI_REASON_ASSOC_LEAVE) {
                error = disconnect_error(message.reason);
                break;
            }
        }
    }
    if (error[0] != '\0') {
        esp_wifi_disconnect();
    }
    wifi_scan_release_radio();
    return error;
}

static void set_joining(bool value)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    joining = value;
    xSemaphoreGive(lock);
}

static void lan_task(void *arg)
{
    credentials_t saved = {0};
    bool has_saved = read_credentials(&saved);
    bool retry = has_saved;
    bool startup = true;
    const char *trial_error = "";
    bool connected = false;

    for (;;) {
        message_t message;
        const TickType_t wait = retry ? (startup ? 0 : pdMS_TO_TICKS(20000)) : portMAX_DELAY;
        startup = false;
        if (xQueueReceive(messages, &message, wait) != pdPASS) {
            xSemaphoreTake(lock, portMAX_DELAY);
            if (joining) {
                xSemaphoreGive(lock);
                continue;
            }
            joining = true;
            xSemaphoreGive(lock);
            set_status("connecting", trial_error, NULL);
            esp_netif_ip_info_t ip;
            const char *error = connect_saved_or_pending(&saved, &ip);
            connected = error[0] == '\0';
            retry = !connected;
            if (connected) {
                publish_address(&ip, trial_error);
            } else {
                set_status("disconnected", trial_error[0] ? trial_error : error, NULL);
            }
            set_joining(false);
            continue;
        }

        if (message.kind == FORGET_REQUEST) {
            if (erase_credentials() != ESP_OK) {
                esp_netif_ip_info_t ip;
                const bool has_ip = connected && esp_netif_get_ip_info(sta_netif, &ip) == ESP_OK;
                set_status(has_ip ? "connected" : "failed", "save", has_ip ? &ip.ip : NULL);
            } else {
                memset(&saved, 0, sizeof(saved));
                has_saved = retry = connected = false;
                trial_error = "";
                esp_wifi_disconnect();
                set_status("unconfigured", "", NULL);
            }
            set_joining(false);
        } else if (message.kind == JOIN_REQUEST) {
            credentials_t trial;
            xSemaphoreTake(lock, portMAX_DELAY);
            trial = pending;
            memset(&pending, 0, sizeof(pending));
            xSemaphoreGive(lock);

            esp_netif_ip_info_t ip;
            trial_error = connect_saved_or_pending(&trial, &ip);
            connected = trial_error[0] == '\0';
            retry = !connected && has_saved;
            if (connected) {
                if (save_credentials(&trial) == ESP_OK) {
                    saved = trial;
                    has_saved = true;
                } else {
                    trial_error = "save";
                }
                publish_address(&ip, trial_error);
            } else {
                set_status("failed", trial_error, NULL);
            }
            memset(&trial, 0, sizeof(trial));
            set_joining(false);
        } else if (message.kind == GOT_ADDRESS && connected) {
            publish_address(&message.ip, trial_error);
        } else if (connected && message.kind != GOT_ADDRESS) {
            connected = false;
            retry = has_saved;
            set_status("disconnected", trial_error, NULL);
        }
    }
}

esp_err_t lan_wifi_prepare(void)
{
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    if (err != ESP_OK) {
        return err;
    }
    snprintf(hostname, sizeof(hostname), "openwilo-c5-%02x%02x", mac[4], mac[5]);

    sta_netif = esp_netif_create_default_wifi_sta();
    messages = xQueueCreate(12, sizeof(message_t));
    lock = xSemaphoreCreateMutex();
    if (sta_netif == NULL || messages == NULL || lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    err = esp_netif_set_hostname(sta_netif, hostname);
    if (err == ESP_OK) {
        err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_link_event, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_link_event, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_link_event, NULL);
    }
    return err;
}

esp_err_t lan_wifi_start(void)
{
    const esp_err_t mdns_err = mdns_init();
    esp_err_t err = mdns_err;
    if (err == ESP_OK) {
        err = mdns_hostname_set(hostname);
    }
    if (err == ESP_OK) {
        err = mdns_service_add(hostname, "_http", "_tcp", 80, NULL, 0);
    }
    if (err != ESP_OK) {
        if (mdns_err == ESP_OK) {
            mdns_free();
        }
        ESP_LOGW(TAG, "mDNS: %s", esp_err_to_name(err));
    } else {
        xSemaphoreTake(lock, portMAX_DELAY);
        current.mdns_ready = true;
        xSemaphoreGive(lock);
    }
    return xTaskCreate(lan_task, "lan_wifi", 4096, NULL, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t lan_wifi_join(const uint8_t *ssid, size_t ssid_length,
                       const uint8_t *password, size_t password_length)
{
    if (ssid_length == 0 || ssid_length > sizeof(pending.ssid) ||
        (password_length != 0 && password_length < 8) ||
        password_length > sizeof(pending.password) ||
        memchr(ssid, '\0', ssid_length) != NULL || memchr(password, '\0', password_length) != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (password_length == sizeof(pending.password)) {
        for (size_t i = 0; i < password_length; ++i) {
            if (!isxdigit(password[i])) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!joining) {
        memset(&pending, 0, sizeof(pending));
        memcpy(pending.ssid, ssid, ssid_length);
        memcpy(pending.password, password, password_length);
        const message_t request = { .kind = JOIN_REQUEST };
        if (xQueueSend(messages, &request, 0) == pdPASS) {
            joining = true;
            current.state = "connecting";
            current.error = "";
            current.ip[0] = '\0';
            err = ESP_OK;
        } else {
            memset(&pending, 0, sizeof(pending));
        }
    }
    xSemaphoreGive(lock);
    return err;
}

esp_err_t lan_wifi_forget(void)
{
    const message_t request = { .kind = FORGET_REQUEST };
    xSemaphoreTake(lock, portMAX_DELAY);
    const bool accepted = !joining && xQueueSend(messages, &request, 0) == pdPASS;
    if (accepted) {
        joining = true;
        current.state = "connecting";
        current.error = "";
    }
    xSemaphoreGive(lock);
    return accepted ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void lan_wifi_status(lan_wifi_status_t *status)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *status = current;
    xSemaphoreGive(lock);
}

const char *lan_wifi_hostname(void)
{
    return hostname;
}
