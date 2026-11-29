#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lan_wifi.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "web_scan.h"
#include "wifi_scan.h"

extern const char page_start[] asm("_binary_index_html_start");
extern const char page_end[] asm("_binary_index_html_end");
extern const char icon_start[] asm("_binary_openwilo_png_start");
extern const char icon_end[] asm("_binary_openwilo_png_end");
extern const char touch_icon_start[] asm("_binary_apple_touch_icon_png_start");
extern const char touch_icon_end[] asm("_binary_apple_touch_icon_png_end");
extern const char app_icon_start[] asm("_binary_app_icon_png_start");
extern const char app_icon_end[] asm("_binary_app_icon_png_end");
extern const char manifest_start[] asm("_binary_app_webmanifest_start");
extern const char manifest_end[] asm("_binary_app_webmanifest_end");
extern const char setup_start[] asm("_binary_wifi_setup_html_start");
extern const char setup_end[] asm("_binary_wifi_setup_html_end");

typedef struct {
    const char *start;
    const char *end;
    const char *type;
} web_asset_t;

typedef struct {
    unsigned refs; // Protected by state_lock once published.
    size_t length;
    char json[];
} scan_snapshot_t;

static const web_asset_t page = { page_start, page_end, "text/html; charset=utf-8" };
static const web_asset_t setup = { setup_start, setup_end, "text/html; charset=utf-8" };
static const web_asset_t icon = { icon_start, icon_end, "image/png" };
static const web_asset_t touch_icon = { touch_icon_start, touch_icon_end, "image/png" };
static const web_asset_t app_icon = { app_icon_start, app_icon_end, "image/png" };
static const web_asset_t manifest = { manifest_start, manifest_end, "application/manifest+json" };

static SemaphoreHandle_t state_lock;
static TaskHandle_t worker;
static bool running;
static uint32_t boot_id;
static uint32_t revision;
static esp_err_t scan_error;
static scan_snapshot_t *result;
static char hotspot[33];
static char password[13];

esp_err_t web_scan_configure_ap(void)
{
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    if (err != ESP_OK) {
        return err;
    }
    snprintf(hotspot, sizeof(hotspot), "OpenWilo-C5-%02X%02X", mac[4], mac[5]);

    err = nvs_flash_init();
    if (err != ESP_OK) {
        return err;
    }
    nvs_handle_t handle;
    err = nvs_open("openwilo_web", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    size_t length = sizeof(password);
    err = nvs_get_str(handle, "ap_password", password, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        snprintf(password, sizeof(password), "%08" PRIx32 "%04" PRIx32,
                 esp_random(), esp_random() & 0xffff);
        err = nvs_set_str(handle, "ap_password", password);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }

    if (esp_netif_create_default_wifi_ap() == NULL) {
        return ESP_ERR_NO_MEM;
    }
    wifi_config_t config = {
        .ap = {
            .channel = 1,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .max_connection = 4,
        },
    };
    memcpy(config.ap.ssid, hotspot, strlen(hotspot));
    memcpy(config.ap.password, password, sizeof(password));
    err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    return err == ESP_OK ? esp_wifi_set_config(WIFI_IF_AP, &config) : err;
}

static scan_snapshot_t *serialize_records(const wifi_ap_record_t *records, uint16_t count)
{
    const size_t capacity = 3 + (size_t)count * 260;
    scan_snapshot_t *snapshot = malloc(sizeof(*snapshot) + capacity);
    if (snapshot == NULL) {
        return NULL;
    }
    char *json = snapshot->json;
    size_t used = 0;
    json[used++] = '[';
    for (uint16_t i = 0; i < count; ++i) {
        const wifi_ap_record_t *ap = &records[i];
        const wifi_channel_info_t info = wifi_scan_channel_info(ap);
        char ssid[65];
        static const char hex[] = "0123456789abcdef";
        const size_t length = wifi_scan_ssid_length(ap);
        for (size_t j = 0; j < length; ++j) {
            ssid[j * 2] = hex[ap->ssid[j] >> 4];
            ssid[j * 2 + 1] = hex[ap->ssid[j] & 15];
        }
        ssid[length * 2] = '\0';

        const unsigned phy = (ap->phy_11b << 0) | (ap->phy_11g << 1) |
                             (ap->phy_11a << 2) | (ap->phy_11n << 3) |
                             (ap->phy_11ac << 4) | (ap->phy_11ax << 5);
        const int size = snprintf(json + used, capacity - used,
            "%s{\"ssid_hex\":\"%s\",\"bssid\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
            "\"band\":%s,\"channel\":%u,\"rssi\":%d,\"width\":%u,"
            "\"centers\":[%u,%u],\"segments\":%u,\"auth\":%d,\"phy_mask\":%u,"
            "\"country_bytes\":[%u,%u]}",
            i == 0 ? "" : ",", ssid,
            ap->bssid[0], ap->bssid[1], ap->bssid[2],
            ap->bssid[3], ap->bssid[4], ap->bssid[5],
            ap->primary <= 14 ? "2.4" : "5", ap->primary, ap->rssi, info.width_mhz,
            info.centers_mhz[0], info.centers_mhz[1], info.center_count, ap->authmode, phy,
            (unsigned char)ap->country.cc[0], (unsigned char)ap->country.cc[1]);
        if (size < 0 || (size_t)size >= capacity - used - 1) {
            free(snapshot);
            return NULL;
        }
        used += size;
    }
    json[used++] = ']';
    json[used] = '\0';
    snapshot->refs = 1;
    snapshot->length = used;
    return snapshot;
}

static void release_snapshot(scan_snapshot_t *snapshot)
{
    if (snapshot != NULL && --snapshot->refs == 0) {
        free(snapshot);
    }
}

static void scan_worker(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        wifi_ap_record_t *records;
        uint16_t count;
        esp_err_t err = wifi_scan_collect(&records, &count);
        scan_snapshot_t *snapshot = err == ESP_OK ? serialize_records(records, count) : NULL;
        free(records);
        if (err == ESP_OK && snapshot == NULL) {
            err = ESP_ERR_NO_MEM;
        }

        xSemaphoreTake(state_lock, portMAX_DELAY);
        if (snapshot != NULL) {
            release_snapshot(result);
            result = snapshot;
            ++revision;
        }
        scan_error = err;
        running = false;
        xSemaphoreGive(state_lock);
    }
}

static esp_err_t serve_asset(httpd_req_t *req)
{
    const web_asset_t *asset = req->user_ctx;
    httpd_resp_set_type(req, asset->type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, asset->start, asset->end - asset->start);
}

static esp_err_t start_scan(httpd_req_t *req)
{
    char header[2];
    if (req->content_len != 0 ||
        httpd_req_get_hdr_value_str(req, "X-OpenWilo-Scan", header, sizeof(header)) != ESP_OK ||
        strcmp(header, "1") != 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid scan request");
    }
    xSemaphoreTake(state_lock, portMAX_DELAY);
    if (!running) {
        running = true;
        scan_error = ESP_OK;
        xTaskNotifyGive(worker);
    }
    xSemaphoreGive(state_lock);
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t serve_result(httpd_req_t *req)
{
    char query[32], since[17] = "";
    const bool has_since =
        httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "since", since, sizeof(since)) == ESP_OK;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    xSemaphoreTake(state_lock, portMAX_DELAY);
    char token[17];
    snprintf(token, sizeof(token), "%08" PRIx32 "%08" PRIx32, boot_id, revision);
    const bool unchanged = has_since && strcmp(since, token) == 0;
    scan_snapshot_t *snapshot = unchanged ? NULL : result;
    if (snapshot != NULL) {
        ++snapshot->refs;
    }
    char prefix[192];
    snprintf(prefix, sizeof(prefix),
        "{\"running\":%s,\"revision\":%" PRIu32 ",\"token\":\"%s\",\"country\":\"%s\",\"error\":\"%s\"%s",
        running ? "true" : "false", revision, token, CONFIG_WIFI_SCAN_COUNTRY_CODE,
        scan_error == ESP_OK ? "" : esp_err_to_name(scan_error), unchanged ? "}" : ",\"aps\":");
    xSemaphoreGive(state_lock);

    if (unchanged) {
        return httpd_resp_sendstr(req, prefix);
    }

    esp_err_t err = httpd_resp_sendstr_chunk(req, prefix);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, snapshot == NULL ? "[]" : snapshot->json,
                                   snapshot == NULL ? 2 : snapshot->length);
    }
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, "}");
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    if (snapshot != NULL) {
        xSemaphoreTake(state_lock, portMAX_DELAY);
        release_snapshot(snapshot);
        xSemaphoreGive(state_lock);
    }
    return err;
}

static bool is_hotspot_request(httpd_req_t *req)
{
    esp_netif_ip_info_t ap;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (netif == NULL || esp_netif_get_ip_info(netif, &ap) != ESP_OK) {
        return false;
    }

    struct sockaddr_storage local;
    socklen_t size = sizeof(local);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &size) != 0) {
        return false;
    }
    bool at_hotspot = false;
    if (local.ss_family == AF_INET) {
        const struct sockaddr_in *ipv4 = (const struct sockaddr_in *)&local;
        at_hotspot = ipv4->sin_addr.s_addr == ap.ip.addr;
    }
#if CONFIG_LWIP_IPV6
    if (local.ss_family == AF_INET6) {
        const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *)&local;
        at_hotspot = IN6_IS_ADDR_V4MAPPED(&ipv6->sin6_addr) &&
                     memcmp(ipv6->sin6_addr.s6_addr + 12, &ap.ip.addr, 4) == 0;
    }
#endif
    char host[24], ip[16];
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ap.ip));
    return at_hotspot &&
           httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
           (strcmp(host, ip) == 0 ||
            (strncmp(host, ip, strlen(ip)) == 0 && strcmp(host + strlen(ip), ":80") == 0));
}

static esp_err_t serve_wifi_status(httpd_req_t *req)
{
    lan_wifi_status_t status;
    lan_wifi_status(&status);
    char json[256];
    snprintf(json, sizeof(json),
        "{\"state\":\"%s\",\"error\":\"%s\",\"ip\":\"%s\","
        "\"hostname\":\"%s.local\",\"mdns\":%s,\"can_configure\":%s}",
        status.state, status.error, status.ip, lan_wifi_hostname(),
        status.mdns_ready ? "true" : "false", is_hotspot_request(req) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t configure_wifi(httpd_req_t *req)
{
    char header[2];
    if (!is_hotspot_request(req) ||
        httpd_req_get_hdr_value_str(req, "X-OpenWilo-WiFi", header, sizeof(header)) != ESP_OK ||
        strcmp(header, "1") != 0) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Join the OpenWilo hotspot to configure Wi-Fi");
    }

    if (req->method == HTTP_DELETE) {
        if (req->content_len != 0) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unexpected request body");
        }
        if (lan_wifi_forget() != ESP_OK) {
            httpd_resp_set_status(req, "409 Conflict");
            return httpd_resp_sendstr(req, "Connection already in progress");
        }
        httpd_resp_set_status(req, "202 Accepted");
        return httpd_resp_send(req, NULL, 0);
    }

    // Length-prefixed UTF-8 bytes keep credentials out of URLs and logs.
    uint8_t body[2 + 32 + 64];
    if (req->content_len < 3 || req->content_len > sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid credentials");
    }
    size_t received = 0;
    while (received < req->content_len) {
        int bytes = httpd_req_recv(req, (char *)body + received, req->content_len - received);
        if (bytes <= 0) {
            return ESP_FAIL;
        }
        received += bytes;
    }

    const size_t ssid_length = body[0], password_length = body[1];
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (2 + ssid_length + password_length == received) {
        err = lan_wifi_join(body + 2, ssid_length, body + 2 + ssid_length, password_length);
    }
    memset(body, 0, sizeof(body));
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid credentials");
    }
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "Connection already in progress");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, NULL, 0);
}
esp_err_t web_scan_start(void)
{
    boot_id = esp_random();
    state_lock = xSemaphoreCreateMutex();
    if (state_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const httpd_uri_t endpoints[] = {
        { .uri = "/", .method = HTTP_GET, .handler = serve_asset, .user_ctx = (void *)&page },
        { .uri = "/openwilo.png", .method = HTTP_GET, .handler = serve_asset, .user_ctx = (void *)&icon },
        { .uri = "/apple-touch-icon.png", .method = HTTP_GET, .handler = serve_asset, .user_ctx = (void *)&touch_icon },
        { .uri = "/app-icon.png", .method = HTTP_GET, .handler = serve_asset, .user_ctx = (void *)&app_icon },
        { .uri = "/app.webmanifest", .method = HTTP_GET, .handler = serve_asset, .user_ctx = (void *)&manifest },
        { .uri = "/wifi", .method = HTTP_GET, .handler = serve_asset, .user_ctx = (void *)&setup },
        { .uri = "/api/wifi", .method = HTTP_GET, .handler = serve_wifi_status },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = configure_wifi },
        { .uri = "/api/wifi", .method = HTTP_DELETE, .handler = configure_wifi },
        { .uri = "/api/scan", .method = HTTP_GET, .handler = serve_result },
        { .uri = "/api/scan", .method = HTTP_POST, .handler = start_scan },
    };
    const size_t endpoint_count = sizeof(endpoints) / sizeof(endpoints[0]);
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_uri_handlers = endpoint_count;
    config.send_wait_timeout = 3;
    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err == ESP_OK &&
        xTaskCreate(scan_worker, "web_scan", 4096, NULL, 4, &worker) != pdPASS) {
        err = ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; err == ESP_OK && i < endpoint_count; ++i) {
        err = httpd_register_uri_handler(server, &endpoints[i]);
    }
    if (err != ESP_OK) {
        if (server != NULL) {
            httpd_stop(server);
        }
        if (worker != NULL) {
            vTaskDelete(worker);
        }
        vSemaphoreDelete(state_lock);
        return err;
    }
    return ESP_OK;
}

void web_scan_print_access(void)
{
    printf("WEB|%s|%s|http://192.168.4.1/\n", hotspot, password);
    lan_wifi_status_t status;
    lan_wifi_status(&status);
    if (status.ip[0] != '\0') {
        printf("LAN|http://%s/|http://%s.local/\n", status.ip, lan_wifi_hostname());
    }
}
