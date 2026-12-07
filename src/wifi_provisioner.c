/*
 * SPDX-FileCopyrightText: 2026 Michael Teeuw
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Main orchestration: boot flow, connect-or-provision logic.
 */

#include "wifi_prov_internal.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "freertos/event_groups.h"

#define CONNECTED_BIT BIT0

static const char *TAG = "wifi_prov";

static wifi_prov_config_t s_config;
static esp_netif_t       *s_sta_netif = NULL;
static EventGroupHandle_t s_connected_event;
static bool               s_connected = false;
static bool               s_initialized = false;

/* Event base declared/defined in http_server.c */
ESP_EVENT_DECLARE_BASE(WIFI_PROV_EVENT);
enum { WIFI_PROV_EVENT_CREDENTIALS_SET };

typedef struct {
    char ssid[33];
    char password[65];
} wifi_prov_creds_t;

/* ── Portal credential callback ─────────────────────────────────────── */

static void on_credentials_set(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    ESP_LOGI(TAG, "STA connected via portal, tearing down AP …");

    /* Tear down portal services */
    http_server_stop();
    dns_server_stop();

    /* Switch from APSTA to STA-only (drops the AP, keeps STA connected) */
    esp_wifi_set_mode(WIFI_MODE_STA);

    /* Get a reference to the STA netif (created by wifi_ap_start in APSTA mode) */
    s_sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

    s_connected = true;
    xEventGroupSetBits(s_connected_event, CONNECTED_BIT);
    if (s_config.on_connected) {
        s_config.on_connected();
    }
}

/* ── Public API ─────────────────────────────────────────────────────── */

esp_err_t wifi_prov_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_initialized = true;
    return ESP_OK;
}

esp_err_t wifi_prov_start(const wifi_prov_config_t *config)
{
    if (!config || config->field_count > WIFI_PROV_MAX_FIELDS ||
        (config->field_count && (!config->fields || !config->save_fields))) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < config->field_count; i++) {
        const wifi_prov_field_t *field = &config->fields[i];
        if (!field->name || !field->label || !field->name[0] || strlen(field->name) > 24 ||
            strspn(field->name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(field->name) ||
            strcmp(field->name, "ssid") == 0 || strcmp(field->name, "password") == 0 ||
            (field->choices && !field->choice_count) || (!field->choices && field->choice_count) ||
            (field->integer && (field->choices || field->min > field->max))) {
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(field->name, config->fields[j].name) == 0) return ESP_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < field->choice_count; j++) {
            if (!field->choices[j] || !field->choices[j][0] ||
                strlen(field->choices[j]) > WIFI_PROV_FIELD_VALUE_MAX) return ESP_ERR_INVALID_ARG;
        }
    }

    ESP_ERROR_CHECK(wifi_prov_init());

    s_config = *config;
    s_connected = false;
    s_connected_event = xEventGroupCreate();

    /* Register for portal credential events */
    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_PROV_EVENT, WIFI_PROV_EVENT_CREDENTIALS_SET,
        on_credentials_set, NULL));

    /* Try loading stored credentials */
    char ssid[33]     = {0};
    char password[65] = {0};
    esp_err_t err = nvs_store_load(ssid, sizeof(ssid),
                                   password, sizeof(password));

    if (!s_config.force_portal && err == ESP_OK && ssid[0] != '\0') {
        ESP_LOGI(TAG, "Found stored credentials, attempting STA connection …");

        s_sta_netif = esp_netif_create_default_wifi_sta();
        wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&wifi_init));

        err = wifi_sta_connect(ssid, password, s_config.max_retries);
        if (err == ESP_OK) {
            s_connected = true;
            xEventGroupSetBits(s_connected_event, CONNECTED_BIT);
            if (s_config.on_connected) {
                s_config.on_connected();
            }
            return ESP_OK;
        }

        ESP_LOGW(TAG, "STA connection failed, starting provisioning portal");
        /* wifi_sta_connect already called esp_wifi_stop() on failure,
           clean up the STA netif before starting AP */
        esp_wifi_deinit();
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = NULL;
    } else {
        ESP_LOGI(TAG, "No stored credentials, starting provisioning portal");
    }

    /* Start AP + captive portal */
    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init));

    wifi_ap_start(&s_config);
    dns_server_start();
    http_server_start(s_config.http_port, &s_config);

    if (s_config.on_portal_start) {
        s_config.on_portal_start();
    }

    return ESP_OK;
}

esp_err_t wifi_prov_stop(void)
{
    http_server_stop();
    dns_server_stop();
    wifi_ap_stop();
    esp_wifi_stop();
    esp_wifi_deinit();

    if (s_sta_netif) {
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = NULL;
    }

    if (s_connected_event) {
        vEventGroupDelete(s_connected_event);
        s_connected_event = NULL;
    }

    esp_event_handler_unregister(WIFI_PROV_EVENT,
                                 WIFI_PROV_EVENT_CREDENTIALS_SET,
                                 on_credentials_set);

    s_connected = false;
    return ESP_OK;
}

esp_err_t wifi_prov_wait_for_connection(TickType_t timeout_ticks)
{
    if (s_connected) {
        return ESP_OK;
    }

    EventBits_t bits = xEventGroupWaitBits(s_connected_event,
        CONNECTED_BIT, pdFALSE, pdTRUE, timeout_ticks);

    return (bits & CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t wifi_prov_erase_credentials(void)
{
    ESP_ERROR_CHECK(wifi_prov_init());
    return nvs_store_erase();
}

bool wifi_prov_is_connected(void)
{
    return s_connected;
}

esp_err_t wifi_prov_get_ip_info(esp_netif_ip_info_t *ip_info)
{
    if (!s_connected || !s_sta_netif) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_netif_get_ip_info(s_sta_netif, ip_info);
}
