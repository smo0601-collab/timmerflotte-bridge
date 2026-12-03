/*
 * Weboberfläche + JSON-API
 *
 *   GET  /                     Weboberfläche (main/web/index.html, in die Firmware eingebettet)
 *   GET  /api/state            Thread-Status, Pairing-Status, alle Sensoren mit Messwerten
 *   GET  /api/history?node=ID  24-h-Verlauf eines Sensors
 *   POST /api/pair             {"code":"MT:... oder 11-stellig","name":"Bad"}
 *   POST /api/rename           {"node":"1001","name":"Küche"}
 *   POST /api/remove           {"node":"1001"}
 *   GET  /api/history?node=ID&range=day|week|month|year
 *   GET  /api/export.csv?node=ID   alle Stundenwerte als CSV (Excel)
 *   GET  /api/alerts / POST /api/alerts / POST /api/alerts/test   E-Mail-Benachrichtigungen
 *   GET  /api/auth             {"set":true|false}
 *   POST /api/password         {"user":"admin","password":"..."}
 *
 * Alle Pfade sind per HTTP Basic Auth geschützt, sobald ein Passwort gesetzt ist.
 */
#include "web_server.h"
#include "sensor_manager.h"
#include "web_auth.h"
#include "alerts.h"
#include "history_store.h"

#include <ctype.h>
#include <time.h>
#include <vector>
#include <algorithm>

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include <esp_http_server.h>
#include <esp_log.h>

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static httpd_handle_t s_server = nullptr;

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", msg);
    char *s = cJSON_PrintUnformatted(o);
    esp_err_t r = send_json(req, status, s ? s : "{\"ok\":false}");
    cJSON_free(s);
    cJSON_Delete(o);
    return r;
}

/* Liest den Request-Body als JSON (max. 1 KB). Gibt nullptr bei Fehler zurück. */
static cJSON *read_json_body(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > 2048) {
        return nullptr;
    }
    char buf[2049];
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return nullptr;
        }
        got += r;
    }
    buf[got] = 0;
    return cJSON_Parse(buf);
}

static bool parse_node_id(const char *s, uint64_t *out)
{
    if (!s || !s[0]) {
        return false;
    }
    char *end = nullptr;
    *out = strtoull(s, &end, 16);
    return end && *end == 0 && *out != 0;
}

static const char *json_str(cJSON *obj, const char *key)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(item) ? item->valuestring : nullptr;
}

/* ------------------------------------------------------------ Handler */

static esp_err_t index_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // EMBED_TXTFILES hängt ein Nullbyte an, das nicht mitgeschickt wird.
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t state_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char *json = sensors_state_json();
    if (!json) {
        return send_error(req, "500 Internal Server Error", "Kein Speicher");
    }
    esp_err_t r = send_json(req, "200 OK", json);
    cJSON_free(json);
    return r;
}

static esp_err_t history_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char query[64] = {0};
    char node[24] = {0};
    uint64_t node_id = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "node", node, sizeof(node)) != ESP_OK || !parse_node_id(node, &node_id)) {
        return send_error(req, "400 Bad Request", "Parameter node fehlt");
    }
    char range[8] = "day";
    httpd_query_key_value(query, "range", range, sizeof(range));
    char *json = sensors_history_json(node_id, range);
    if (!json) {
        return send_error(req, "404 Not Found", "Sensor unbekannt");
    }
    esp_err_t r = send_json(req, "200 OK", json);
    cJSON_free(json);
    return r;
}

static esp_err_t pair_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    if (!body) {
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    char err[160] = {0};
    esp_err_t res = sensors_pair(json_str(body, "code"), json_str(body, "name"), err, sizeof(err));
    cJSON_Delete(body);
    if (res != ESP_OK) {
        return send_error(req, "400 Bad Request", err);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t rename_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    uint64_t node_id = 0;
    if (!body || !parse_node_id(json_str(body, "node"), &node_id)) {
        cJSON_Delete(body);
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    esp_err_t res = sensors_rename(node_id, json_str(body, "name"));
    cJSON_Delete(body);
    if (res != ESP_OK) {
        return send_error(req, "400 Bad Request", "Umbenennen fehlgeschlagen");
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t remove_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    uint64_t node_id = 0;
    if (!body || !parse_node_id(json_str(body, "node"), &node_id)) {
        cJSON_Delete(body);
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    cJSON_Delete(body);
    if (sensors_remove(node_id) != ESP_OK) {
        return send_error(req, "404 Not Found", "Sensor unbekannt");
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t auth_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    return send_json(req, "200 OK", web_auth_is_set() ? "{\"set\":true}" : "{\"set\":false}");
}

static esp_err_t password_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) { // ohne gesetztes Passwort offen (Ersteinrichtung)
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    if (!body) {
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    esp_err_t res = web_auth_set(json_str(body, "user"), json_str(body, "password"));
    cJSON_Delete(body);
    if (res != ESP_OK) {
        return send_error(req, "400 Bad Request", "Benutzername ohne ':' und Passwort mit 6–64 Zeichen angeben.");
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static void collect_cb(const hist_rec_t *r, void *ctx)
{
    static_cast<std::vector<hist_rec_t> *>(ctx)->push_back(*r);
}

static esp_err_t export_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char query[64] = {0};
    char node[24] = {0};
    uint64_t node_id = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "node", node, sizeof(node)) != ESP_OK || !parse_node_id(node, &node_id)) {
        return send_error(req, "400 Bad Request", "Parameter node fehlt");
    }
    char name[TF_NAME_LEN] = "sensor";
    if (!sensors_get_name(node_id, name, sizeof(name))) {
        return send_error(req, "404 Not Found", "Sensor unbekannt");
    }
    std::vector<hist_rec_t> recs;
    recs.reserve(2048);
    history_store_foreach(node_id, collect_cb, &recs);
    std::sort(recs.begin(), recs.end(), [](const hist_rec_t &a, const hist_rec_t &b) { return a.hour < b.hour; });

    // Dateiname nur aus ASCII-Buchstaben/Ziffern
    char fname[40];
    size_t o = 0;
    for (const char *p = name; *p && o < 24; p++) {
        if (isalnum(static_cast<unsigned char>(*p))) fname[o++] = *p;
    }
    fname[o] = 0;
    char disp[96];
    snprintf(disp, sizeof(disp), "attachment; filename=\"raumklima_%s.csv\"", o ? fname : "sensor");
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);

    char buf[1024];
    size_t used = snprintf(buf, sizeof(buf), "\xEF\xBB\xBFZeit;Temperatur (°C);Luftfeuchte (%%)\r\n");
    for (const auto &r : recs) {
        time_t t = static_cast<time_t>(r.hour) * 3600;
        struct tm tm;
        localtime_r(&t, &tm);
        char ts[20], tv[12] = "", hv[12] = "";
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:00", &tm);
        if (r.temp != INT16_MIN) snprintf(tv, sizeof(tv), "%d,%02d", r.temp / 100, abs(r.temp % 100));
        if (r.temp < 0 && r.temp > -100) snprintf(tv, sizeof(tv), "-0,%02d", abs(r.temp % 100));
        if (r.hum != 0xFFFF) snprintf(hv, sizeof(hv), "%u,%02u", r.hum / 100, r.hum % 100);
        used += snprintf(buf + used, sizeof(buf) - used, "%s;%s;%s\r\n", ts, tv, hv);
        if (used > sizeof(buf) - 64) {
            if (httpd_resp_send_chunk(req, buf, used) != ESP_OK) return ESP_FAIL;
            used = 0;
        }
    }
    if (used) httpd_resp_send_chunk(req, buf, used);
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t alerts_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char *json = alerts_config_json();
    esp_err_t r = send_json(req, "200 OK", json ? json : "{}");
    cJSON_free(json);
    return r;
}

static esp_err_t alerts_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    if (!body) {
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    char *raw = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    char err[160] = {0};
    esp_err_t res = alerts_save_json(raw, err, sizeof(err));
    cJSON_free(raw);
    if (res != ESP_OK) {
        return send_error(req, "400 Bad Request", err);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t alerts_test_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    alerts_send_test();
    return send_json(req, "200 OK", "{\"ok\":true}");
}

esp_err_t web_server_start()
{
    if (s_server) {
        return ESP_OK;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 14;
    config.stack_size = 10240;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Webserver konnte nicht starten: %s", esp_err_to_name(err));
        s_server = nullptr;
        return err;
    }

    const httpd_uri_t routes[] = {
        {"/", HTTP_GET, index_get, nullptr},
        {"/api/state", HTTP_GET, state_get, nullptr},
        {"/api/history", HTTP_GET, history_get, nullptr},
        {"/api/pair", HTTP_POST, pair_post, nullptr},
        {"/api/rename", HTTP_POST, rename_post, nullptr},
        {"/api/remove", HTTP_POST, remove_post, nullptr},
        {"/api/auth", HTTP_GET, auth_get, nullptr},
        {"/api/export.csv", HTTP_GET, export_get, nullptr},
        {"/api/alerts", HTTP_GET, alerts_get, nullptr},
        {"/api/alerts", HTTP_POST, alerts_post, nullptr},
        {"/api/alerts/test", HTTP_POST, alerts_test_post, nullptr},
        {"/api/password", HTTP_POST, password_post, nullptr},
    };
    for (const auto &route : routes) {
        httpd_register_uri_handler(s_server, &route);
    }
    ESP_LOGI(TAG, "Webserver läuft auf Port %d", config.server_port);
    return ESP_OK;
}
