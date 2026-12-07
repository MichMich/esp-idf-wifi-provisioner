/*
 * SPDX-FileCopyrightText: 2026 Michael Teeuw
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Captive portal HTTP server: serves the config page and handles form submissions.
 */

#include "wifi_prov_internal.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_event.h"

#include <stdlib.h>
#include <errno.h>

static const char *TAG = "wifi_prov_http";

static httpd_handle_t s_server = NULL;
static const wifi_prov_config_t *s_page_config = NULL;

/* ── Event posted when the user submits credentials ─────────────────── */

ESP_EVENT_DECLARE_BASE(WIFI_PROV_EVENT);
ESP_EVENT_DEFINE_BASE(WIFI_PROV_EVENT);

enum {
    WIFI_PROV_EVENT_CREDENTIALS_SET,
};

typedef struct {
    char ssid[33];
    char password[65];
} wifi_prov_creds_t;

/* ── Embedded HTML (see src/portal.html) ─────────────────────────────── */

extern const uint8_t portal_html_start[]    asm("_binary_portal_html_start");
extern const uint8_t portal_html_end[]      asm("_binary_portal_html_end");

/* ── URL decoding ───────────────────────────────────────────────────── */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static esp_err_t form_value(const char *body, const char *key, char *out, size_t capacity)
{
    char encoded[3 * WIFI_PROV_FIELD_VALUE_MAX + 1];
    out[0] = '\0';
    esp_err_t result = httpd_query_key_value(body, key, encoded, sizeof(encoded));
    if (result != ESP_OK) return result;

    size_t written = 0;
    for (const char *cursor = encoded; *cursor; ++cursor) {
        char byte = *cursor;
        if (byte == '+') {
            byte = ' ';
        } else if (byte == '%') {
            if (!cursor[1] || !cursor[2]) return ESP_ERR_INVALID_ARG;
            int hi = hex_val(cursor[1]);
            int lo = hex_val(cursor[2]);
            if (hi < 0 || lo < 0) return ESP_ERR_INVALID_ARG;
            byte = (char)((hi << 4) | lo);
            cursor += 2;
        }
        if (!byte || written >= capacity - 1) return ESP_ERR_INVALID_ARG;
        out[written++] = byte;
    }
    out[written] = '\0';
    return ESP_OK;
}

static void json_string(httpd_req_t *req, const char *value)
{
    if (!value) value = "";
    httpd_resp_sendstr_chunk(req, "\"");
    const char *start = value;
    for (const char *cursor = value; *cursor; ++cursor) {
        unsigned char byte = (unsigned char)*cursor;
        if (byte >= 32 && byte != '"' && byte != '\\') continue;
        if (cursor > start) httpd_resp_send_chunk(req, start, cursor - start);
        char escaped[7];
        snprintf(escaped, sizeof(escaped), "\\u%04x", (unsigned)byte);
        httpd_resp_sendstr_chunk(req, escaped);
        start = cursor + 1;
    }
    if (*start) httpd_resp_sendstr_chunk(req, start);
    httpd_resp_sendstr_chunk(req, "\"");
}

static esp_err_t config_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    const char *const keys[] = {
        "{\"title\":", ",\"portal_header\":", ",\"portal_subheader\":",
        ",\"connected_header\":", ",\"connected_subheader\":", ",\"footer\":",
    };
    const char *const values[] = {
        s_page_config->page_title, s_page_config->portal_header, s_page_config->portal_subheader,
        s_page_config->connected_header, s_page_config->connected_subheader, s_page_config->page_footer,
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        httpd_resp_sendstr_chunk(req, keys[i]);
        json_string(req, values[i]);
    }
    httpd_resp_sendstr_chunk(req, ",\"fields\":[");
    for (size_t i = 0; i < s_page_config->field_count; ++i) {
        const wifi_prov_field_t *field = &s_page_config->fields[i];
        if (i) httpd_resp_sendstr_chunk(req, ",");
        httpd_resp_sendstr_chunk(req, "{\"name\":");
        json_string(req, field->name);
        httpd_resp_sendstr_chunk(req, ",\"label\":");
        json_string(req, field->label);
        httpd_resp_sendstr_chunk(req, ",\"value\":");
        json_string(req, field->initial_value);
        httpd_resp_sendstr_chunk(req, field->required ? ",\"required\":true" : ",\"required\":false");
        if (field->integer) {
            char limits[64];
            snprintf(limits, sizeof(limits), ",\"integer\":true,\"min\":%d,\"max\":%d", field->min, field->max);
            httpd_resp_sendstr_chunk(req, limits);
        }
        httpd_resp_sendstr_chunk(req, ",\"choices\":[");
        for (size_t choice = 0; choice < field->choice_count; ++choice) {
            if (choice) httpd_resp_sendstr_chunk(req, ",");
            json_string(req, field->choices[choice]);
        }
        httpd_resp_sendstr_chunk(req, "]}");
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    const size_t len = portal_html_end - portal_html_start;
    return httpd_resp_send(req, (const char *)portal_html_start, len);
}

static esp_err_t scan_handler(httpd_req_t *req)
{
    uint16_t ap_count = 0;
    wifi_ap_record_t *ap_records = NULL;

    wifi_scan_config_t scan_cfg = {
        .show_hidden = false,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Scan failed");
        return ESP_FAIL;
    }

    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count == 0) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "[]", 2);
    }

    ap_records = malloc(sizeof(wifi_ap_record_t) * ap_count);
    if (!ap_records) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    esp_wifi_scan_get_ap_records(&ap_count, ap_records);

    /* Deduplicate by SSID, keeping the strongest signal */
    uint16_t unique_count = 0;
    for (int i = 0; i < ap_count; i++) {
        if (ap_records[i].ssid[0] == '\0') continue; /* skip hidden */
        bool dup = false;
        for (int j = 0; j < i; j++) {
            if (strcmp((char *)ap_records[i].ssid, (char *)ap_records[j].ssid) == 0) {
                dup = true;
                if (ap_records[i].rssi > ap_records[j].rssi) {
                    ap_records[j].rssi = ap_records[i].rssi;
                }
                break;
            }
        }
        if (!dup) {
            if (unique_count != i) {
                ap_records[unique_count] = ap_records[i];
            }
            unique_count++;
        }
    }

    /* Build JSON array */
    char *json = malloc(unique_count * 80 + 4);
    if (!json) {
        free(ap_records);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    char *p = json;
    *p++ = '[';
    for (int i = 0; i < unique_count; i++) {
        if (i > 0) *p++ = ',';
        p += sprintf(p, "{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%d}",
                     (char *)ap_records[i].ssid, ap_records[i].rssi,
                     ap_records[i].authmode);
    }
    *p++ = ']';
    *p   = '\0';

    free(ap_records);

    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return ret;
}

static esp_err_t save_handler(httpd_req_t *req)
{
    if (!req->content_len || req->content_len > 1400) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form size");
    }

    char *body = malloc(req->content_len + 1);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    size_t received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) {
            free(body);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Could not read the form");
        }
        received += count;
    }
    body[received] = '\0';

    wifi_prov_creds_t creds = {0};
    esp_err_t ssid_result = form_value(body, "ssid", creds.ssid, sizeof(creds.ssid));
    esp_err_t pass_result = form_value(body, "password", creds.password, sizeof(creds.password));
    bool valid = ssid_result == ESP_OK && creds.ssid[0] &&
                 (pass_result == ESP_OK || pass_result == ESP_ERR_NOT_FOUND);

    wifi_prov_field_value_t fields[WIFI_PROV_MAX_FIELDS];
    char values[WIFI_PROV_MAX_FIELDS][WIFI_PROV_FIELD_VALUE_MAX + 1];
    for (size_t i = 0; i < s_page_config->field_count && valid; ++i) {
        const wifi_prov_field_t *field = &s_page_config->fields[i];
        esp_err_t result = form_value(body, field->name, values[i], sizeof(values[i]));
        valid = (result == ESP_OK || (result == ESP_ERR_NOT_FOUND && !field->required)) &&
                (!field->required || values[i][0]);
        if (valid && values[i][0] && field->integer) {
            char *end;
            errno = 0;
            long number = strtol(values[i], &end, 10);
            valid = end != values[i] && !*end && !errno && number >= field->min && number <= field->max;
        }
        if (valid && values[i][0] && field->choices) {
            valid = false;
            for (size_t choice = 0; choice < field->choice_count; ++choice) {
                if (strcmp(values[i], field->choices[choice]) == 0) {
                    valid = true;
                    break;
                }
            }
        }
        fields[i] = (wifi_prov_field_value_t){ .name = field->name, .value = values[i] };
    }
    free(body);
    if (!valid) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Check the form fields and try again.\"}");
    }

    /* Try connecting while keeping the AP alive */
    esp_err_t err = wifi_sta_try_connect(creds.ssid, creds.password);

    httpd_resp_set_type(req, "application/json");

    if (err == ESP_OK) {
        if (s_page_config->field_count) {
            err = s_page_config->save_fields(fields, s_page_config->field_count);
        }
        if (err == ESP_OK) err = nvs_store_save(creds.ssid, creds.password);
        if (err != ESP_OK) {
            esp_wifi_disconnect();
            return httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Could not save your settings. Try again.\"}");
        }
        httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);

        /* Post event so the orchestrator can switch to STA-only mode */
        esp_event_post(WIFI_PROV_EVENT, WIFI_PROV_EVENT_CREDENTIALS_SET,
                       &creds, sizeof(creds), pdMS_TO_TICKS(100));
    } else {
        httpd_resp_send(req, "{\"success\":false}", HTTPD_RESP_USE_STRLEN);
    }

    return ESP_OK;
}

/* Redirect any unknown path to "/" for captive portal detection */
static esp_err_t redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

/* ── Start / Stop ───────────────────────────────────────────────────── */

esp_err_t http_server_start(uint16_t port, const wifi_prov_config_t *page_config)
{
    if (s_server) {
        return ESP_ERR_INVALID_STATE;
    }

    s_page_config = page_config;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port     = port;
    config.uri_match_fn    = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server (%s)", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uri_root = {
        .uri     = "/",
        .method  = HTTP_GET,
        .handler = root_handler,
    };
    const httpd_uri_t uri_scan = {
        .uri     = "/scan",
        .method  = HTTP_GET,
        .handler = scan_handler,
    };
    const httpd_uri_t uri_save = {
        .uri     = "/save",
        .method  = HTTP_POST,
        .handler = save_handler,
    };
    const httpd_uri_t uri_config = {
        .uri     = "/config",
        .method  = HTTP_GET,
        .handler = config_handler,
    };
    const httpd_uri_t uri_catch_all_get = {
        .uri     = "/*",
        .method  = HTTP_GET,
        .handler = redirect_handler,
    };
    const httpd_uri_t uri_catch_all_post = {
        .uri     = "/*",
        .method  = HTTP_POST,
        .handler = redirect_handler,
    };

    httpd_register_uri_handler(s_server, &uri_root);
    httpd_register_uri_handler(s_server, &uri_config);
    httpd_register_uri_handler(s_server, &uri_scan);
    httpd_register_uri_handler(s_server, &uri_save);
    httpd_register_uri_handler(s_server, &uri_catch_all_get);
    httpd_register_uri_handler(s_server, &uri_catch_all_post);

    ESP_LOGI(TAG, "HTTP server started on port %d", port);
    return ESP_OK;
}

esp_err_t http_server_stop(void)
{
    if (!s_server) {
        return ESP_OK;
    }
    esp_err_t err = httpd_stop(s_server);
    s_server = NULL;
    ESP_LOGI(TAG, "HTTP server stopped");
    return err;
}
