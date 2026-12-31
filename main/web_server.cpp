/*
 * Weboberfläche + JSON-API
 *
 *   GET  /                     Weboberfläche (main/web/index.html, in die Firmware eingebettet)
 *   GET  /api/state            Thread-Status, Pairing-Status, alle Sensoren mit Messwerten
 *   GET  /api/history?node=ID  24-h-Verlauf eines Sensors
 *   POST /api/pair             {"code":"MT:... oder 11-stellig","name":"Bad"}
 *   POST /api/pair/cancel      laufendes Pairing abbrechen
 *   GET  /api/ble              gefundene Bluetooth-Thermometer (SwitchBot)
 *   POST /api/ble/search       {"on":true|false} Suche starten/beenden
 *   POST /api/ble/add          {"mac":"F9666B959CEA","name":"Balkon","outdoor":true}
 *   POST /api/outdoor          {"node":"1001","outdoor":true} als Außensensor führen
 *   POST /api/rename           {"node":"1001","name":"Küche"}
 *   POST /api/remove           {"node":"1001"}
 *   GET  /api/history?node=ID&range=day|week|month|year
 *   GET  /api/events?node=ID       Zustandswechsel eines Tür-/Wassersensors
 *   GET/POST /api/order            Sortierung der Sensorkacheln
 *   GET  /api/online               Online-Update: installierte/neueste Version, Fortschritt
 *   POST /api/online/check         auf GitHub nach neuer Version suchen
 *   POST /api/online/install       neueste Version per WLAN installieren
 *   GET  /api/export.csv?node=ID   alle Stundenwerte als CSV (Excel)
 *   GET  /api/alerts / POST /api/alerts / POST /api/alerts/test   E-Mail-Benachrichtigungen
 *   GET  /api/version          laufende Firmware-Version
 *   POST /api/update           neue Firmware (.bin, roh im Body) -> zweiter App-Slot, Neustart
 *   GET  /api/auth             {"set":true|false}
 *   POST /api/password         {"user":"admin","password":"..."}
 *
 * Alle Pfade sind per HTTP Basic Auth geschützt, sobald ein Passwort gesetzt ist.
 */
#include "web_server.h"
#include "online_update.h"
#include "boot_log.h"

int8_t app_wifi_tx_qdbm();
uint8_t app_brownout_streak();
#include <nvs.h>
#include <esp_wifi.h>
#include "ble_sensors.h"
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
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_http_server.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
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

/* Liest den Request-Body als JSON (max. 8 KB). Gibt nullptr bei Fehler zurück. */
static cJSON *read_json_body(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > 8192) {
        return nullptr;
    }
    char *buf = static_cast<char *>(malloc(req->content_len + 1));
    if (!buf) {
        return nullptr;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            free(buf);
            return nullptr;
        }
        got += r;
    }
    buf[got] = 0;
    cJSON *j = cJSON_Parse(buf);
    free(buf);
    return j;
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

/* Sortierung der Sensorkacheln (gilt für alle Geräte): {"sort":"manual","order":["1005",...]} */
static esp_err_t order_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char buf[600] = "{\"sort\":\"manual\",\"order\":[]}";
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(buf);
        if (nvs_get_str(h, "uiorder", buf, &len) != ESP_OK) {
            strlcpy(buf, "{\"sort\":\"manual\",\"order\":[]}", sizeof(buf));
        }
        nvs_close(h);
    }
    return send_json(req, "200 OK", buf);
}

static esp_err_t order_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *in = read_json_body(req);
    if (!in) {
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    static const char *const kSorts[] = {"manual", "name", "type", "alarm", "temp", "hum"};
    const cJSON *sort = cJSON_GetObjectItemCaseSensitive(in, "sort");
    const char *mode = "manual";
    for (const char *k : kSorts) {
        if (cJSON_IsString(sort) && strcmp(sort->valuestring, k) == 0) mode = k;
    }
    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "sort", mode);
    cJSON *arr = cJSON_AddArrayToObject(out, "order");
    const cJSON *order = cJSON_GetObjectItemCaseSensitive(in, "order");
    const cJSON *it;
    int n = 0;
    cJSON_ArrayForEach(it, order)
    {
        if (cJSON_IsString(it) && strlen(it->valuestring) <= 16 && n++ < 16) {
            cJSON_AddItemToArray(arr, cJSON_CreateString(it->valuestring));
        }
    }
    cJSON_Delete(in);
    char *s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (s && strlen(s) < 600) {
        nvs_handle_t h;
        err = nvs_open("tfbridge", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_str(h, "uiorder", s);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
    }
    esp_err_t r = err == ESP_OK ? send_json(req, "200 OK", s) : send_error(req, "500 Internal Server Error", "Speichern fehlgeschlagen");
    cJSON_free(s);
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

static esp_err_t events_get(httpd_req_t *req)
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
    char *json = sensors_events_json(node_id);
    if (!json) {
        return send_error(req, "404 Not Found", "Sensor unbekannt");
    }
    esp_err_t r = send_json(req, "200 OK", json);
    free(json);
    return r;
}

static esp_err_t online_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char *s = online_update_json();
    esp_err_t r = send_json(req, "200 OK", s ? s : "{}");
    cJSON_free(s);
    return r;
}

static esp_err_t online_check_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    online_update_check_now();
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t online_install_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char err[96] = "";
    if (online_update_install(err, sizeof(err)) != ESP_OK) {
        return send_error(req, "409 Conflict", err);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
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
    const char *t = json_str(body, "type");
    uint8_t type = TF_TYPE_CLIMATE;
    if (t && strcmp(t, "contact") == 0) {
        type = TF_TYPE_CONTACT;
    } else if (t && strcmp(t, "leak") == 0) {
        type = TF_TYPE_LEAK;
    }
    esp_err_t res = sensors_pair(json_str(body, "code"), json_str(body, "name"), type, err, sizeof(err));
    cJSON_Delete(body);
    if (res != ESP_OK) {
        return send_error(req, "400 Bad Request", err);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t pair_cancel_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    sensors_pair_cancel();
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t ble_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char *json = ble_search_json();
    esp_err_t r = send_json(req, "200 OK", json ? json : "{}");
    cJSON_free(json);
    return r;
}

static esp_err_t ble_search_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    const bool on = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(body, "on"));
    cJSON_Delete(body);
    if (!on) {
        ble_search_stop();
        return send_json(req, "200 OK", "{\"ok\":true}");
    }
    char err[120] = {0};
    if (ble_search_start(err, sizeof(err)) != ESP_OK) {
        return send_error(req, "409 Conflict", err);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t ble_add_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    uint64_t mac = 0;
    if (!body || !parse_node_id(json_str(body, "mac"), &mac) || mac >> 48) {
        cJSON_Delete(body);
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    const cJSON *out = cJSON_GetObjectItemCaseSensitive(body, "outdoor");
    const int outdoor = cJSON_IsBool(out) ? (cJSON_IsTrue(out) ? 1 : 0) : -1;
    char err[120] = {0};
    esp_err_t res = ble_search_add(mac, json_str(body, "name"), outdoor, err, sizeof(err));
    cJSON_Delete(body);
    if (res != ESP_OK) {
        return send_error(req, "400 Bad Request", err);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t outdoor_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    cJSON *body = read_json_body(req);
    uint64_t node_id = 0;
    const cJSON *out = cJSON_GetObjectItemCaseSensitive(body, "outdoor");
    if (!body || !parse_node_id(json_str(body, "node"), &node_id) || !cJSON_IsBool(out)) {
        cJSON_Delete(body);
        return send_error(req, "400 Bad Request", "Ungültige Anfrage");
    }
    esp_err_t res = sensors_set_outdoor(node_id, cJSON_IsTrue(out));
    cJSON_Delete(body);
    if (res != ESP_OK) {
        return send_error(req, "404 Not Found", "Sensor unbekannt");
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

static esp_err_t hook_test_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    char query[80] = {0}, on[4] = "1", node[24] = "", mode[4] = "0";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "on", on, sizeof(on));
        httpd_query_key_value(query, "node", node, sizeof(node));
        httpd_query_key_value(query, "mode", mode, sizeof(mode));
    }
    alerts_test_hook(on[0] == '1', node[0] ? strtoull(node, nullptr, 16) : 0, atoi(mode));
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

/* ------------------------------------------------- Firmware-Update */

static esp_err_t version_get(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "version", d->version);
    char built[40];
    snprintf(built, sizeof(built), "%s %s", d->date, d->time);
    cJSON_AddStringToObject(o, "built", built);
    cJSON_AddStringToObject(o, "idf", d->idf_ver);
    cJSON_AddStringToObject(o, "partition", running ? running->label : "?");
    cJSON_AddBoolToObject(o, "ota", next != nullptr);
    // Grund des letzten Neustarts + Zähler für Unterspannung
    const char *rr = "unbekannt";
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: rr = "Strom eingeschaltet"; break;
    case ESP_RST_SW: rr = "Neustart durch Software (z. B. Update)"; break;
    case ESP_RST_PANIC: rr = "Absturz"; break;
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: rr = "Watchdog (hängengeblieben)"; break;
    case ESP_RST_BROWNOUT:
        rr = app_brownout_streak() ? "wiederholte Unterspannung – Netzteil zu schwach"
                                   : "Strom eingeschaltet (kurzer Spannungsanstieg, normal)";
        break;
    case ESP_RST_EXT: rr = "Reset-Taste"; break;
    case ESP_RST_USB: rr = "über USB"; break;
    default: break;
    }
    cJSON_AddStringToObject(o, "reset", rr);
    cJSON_AddBoolToObject(o, "brownout", esp_reset_reason() == ESP_RST_BROWNOUT && app_brownout_streak() > 0);
    uint32_t bo = 0;
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "brownouts2", &bo);
        nvs_close(h);
    }
    cJSON_AddNumberToObject(o, "brownouts", bo);
    cJSON_AddNumberToObject(o, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(o, "softstart", app_brownout_streak());
    char *bl = boot_log_json();
    if (bl) {
        cJSON *arr = cJSON_Parse(bl);
        if (arr) cJSON_AddItemToObject(o, "bootlog", arr);
        cJSON_free(bl);
    }
    int8_t txp = 0;
    if (esp_wifi_get_max_tx_power(&txp) == ESP_OK) {
        cJSON_AddNumberToObject(o, "wifi_tx_dbm", txp / 4.0);
    }
    // Diagnose
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddNumberToObject(o, "wifi_rssi", ap.rssi);
    }
    cJSON_AddNumberToObject(o, "ram_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(o, "ram_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(o, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    nvs_stats_t st;
    if (nvs_get_stats(nullptr, &st) == ESP_OK && st.total_entries) {
        cJSON_AddNumberToObject(o, "nvs_used_pct", 100.0 * st.used_entries / st.total_entries);
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    esp_err_t r = send_json(req, "200 OK", s ? s : "{}");
    cJSON_free(s);
    return r;
}

static void restart_cb(void *)
{
    esp_restart();
}

static esp_err_t update_post(httpd_req_t *req)
{
    if (!web_auth_check(req)) {
        return ESP_OK;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
    if (!part) {
        return send_error(req, "400 Bad Request",
                          "Diese Firmware-Installation hat keinen Update-Platz. Bitte einmalig per USB flashen.");
    }
    if (req->content_len < 100 * 1024 || req->content_len > part->size) {
        return send_error(req, "400 Bad Request", "Datei hat nicht die Größe einer Bridge-Firmware.");
    }

    char *buf = static_cast<char *>(malloc(4096));
    if (!buf) {
        return send_error(req, "500 Internal Server Error", "Kein Speicher");
    }
    const size_t kCheck = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
    size_t remaining = req->content_len;
    esp_ota_handle_t handle = 0;
    bool begun = false;
    esp_err_t err = ESP_OK;
    char msg[160] = {0};
    int64_t last_log = 0;

    while (remaining > 0 && err == ESP_OK) {
        // Ersten Block vollständig lesen, damit die Kennung der Firmware geprüft werden kann
        size_t want = remaining < 4096 ? remaining : 4096;
        size_t got = 0;
        do {
            int r = httpd_req_recv(req, buf + got, want - got);
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            if (r <= 0) {
                err = ESP_FAIL;
                snprintf(msg, sizeof(msg), "Übertragung abgebrochen.");
                break;
            }
            got += r;
        } while (!begun && got < want && got < kCheck);
        if (err != ESP_OK) {
            break;
        }
        if (!begun) {
            esp_app_desc_t desc;
            if (got < kCheck) {
                err = ESP_FAIL;
                snprintf(msg, sizeof(msg), "Datei zu kurz.");
                break;
            }
            memcpy(&desc, buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(desc));
            if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
                strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) != 0) {
                err = ESP_ERR_INVALID_ARG;
                snprintf(msg, sizeof(msg),
                         "Das ist keine Bridge-Firmware. Bitte die Datei timmerflotte_bridge_v….bin wählen.");
                break;
            }
            ESP_LOGI(TAG, "Update auf Version %s startet (Slot %s)", desc.version, part->label);
            err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle);
            if (err != ESP_OK) {
                snprintf(msg, sizeof(msg), "Update konnte nicht gestartet werden (%s).", esp_err_to_name(err));
                break;
            }
            begun = true;
        }
        err = esp_ota_write(handle, buf, got);
        if (err != ESP_OK) {
            snprintf(msg, sizeof(msg), "Schreiben fehlgeschlagen (%s).", esp_err_to_name(err));
            break;
        }
        remaining -= got;
        if (esp_timer_get_time() - last_log > 2000000) {
            last_log = esp_timer_get_time();
            ESP_LOGI(TAG, "Update: noch %u KB", static_cast<unsigned>(remaining / 1024));
        }
    }
    free(buf);

    if (err == ESP_OK) {
        err = esp_ota_end(handle);
        if (err != ESP_OK) {
            snprintf(msg, sizeof(msg), "Firmware-Datei ist beschädigt (Prüfsumme falsch).");
        } else {
            err = esp_ota_set_boot_partition(part);
            if (err != ESP_OK) {
                snprintf(msg, sizeof(msg), "Umschalten fehlgeschlagen (%s).", esp_err_to_name(err));
            }
        }
    } else if (begun) {
        esp_ota_abort(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Update fehlgeschlagen: %s", msg);
        return send_error(req, "400 Bad Request", msg[0] ? msg : esp_err_to_name(err));
    }

    ESP_LOGW(TAG, "Update erfolgreich – Neustart");
    send_json(req, "200 OK", "{\"ok\":true}");
    static esp_timer_handle_t s_restart;
    esp_timer_create_args_t args = {};
    args.callback = restart_cb;
    args.name = "ota_restart";
    if (esp_timer_create(&args, &s_restart) == ESP_OK) {
        esp_timer_start_once(s_restart, 1500 * 1000);
    }
    return ESP_OK;
}

esp_err_t web_server_start()
{
    if (s_server) {
        return ESP_OK;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 32;
    config.recv_wait_timeout = 15;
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
        {"/api/order", HTTP_GET, order_get, nullptr},
        {"/api/order", HTTP_POST, order_post, nullptr},
        {"/api/events", HTTP_GET, events_get, nullptr},
        {"/api/pair", HTTP_POST, pair_post, nullptr},
        {"/api/pair/cancel", HTTP_POST, pair_cancel_post, nullptr},
        {"/api/ble", HTTP_GET, ble_get, nullptr},
        {"/api/ble/search", HTTP_POST, ble_search_post, nullptr},
        {"/api/ble/add", HTTP_POST, ble_add_post, nullptr},
        {"/api/outdoor", HTTP_POST, outdoor_post, nullptr},
        {"/api/rename", HTTP_POST, rename_post, nullptr},
        {"/api/remove", HTTP_POST, remove_post, nullptr},
        {"/api/auth", HTTP_GET, auth_get, nullptr},
        {"/api/export.csv", HTTP_GET, export_get, nullptr},
        {"/api/alerts", HTTP_GET, alerts_get, nullptr},
        {"/api/alerts", HTTP_POST, alerts_post, nullptr},
        {"/api/alerts/test", HTTP_POST, alerts_test_post, nullptr},
        {"/api/alerts/hooktest", HTTP_POST, hook_test_post, nullptr},
        {"/api/version", HTTP_GET, version_get, nullptr},
        {"/api/update", HTTP_POST, update_post, nullptr},
        {"/api/online", HTTP_GET, online_get, nullptr},
        {"/api/online/check", HTTP_POST, online_check_post, nullptr},
        {"/api/online/install", HTTP_POST, online_install_post, nullptr},
        {"/api/password", HTTP_POST, password_post, nullptr},
    };
    for (const auto &route : routes) {
        httpd_register_uri_handler(s_server, &route);
    }
    ESP_LOGI(TAG, "Webserver läuft auf Port %d", config.server_port);
    return ESP_OK;
}
