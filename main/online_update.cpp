#include "online_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_https_ota.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace {

const char *TAG = "online_update";
const char *kApi = "https://api.github.com/repos/smo0601-collab/timmerflotte-bridge/releases/latest";
const char *kUserAgent = "timmerflotte-bridge";

enum state_t { ST_IDLE, ST_CHECKING, ST_DOWNLOADING, ST_DONE, ST_ERROR };

struct info_t {
    state_t state;
    char latest[24];     // ohne „v“
    char url[384];       // Download der .bin
    char asset[64];
    char notes[1200];
    char error[160];
    bool available;
    time_t checked;      // 0 = noch nie
    int progress;        // 0..100
    int size;
};

info_t s_info;
SemaphoreHandle_t s_mtx;
TaskHandle_t s_task;
esp_timer_handle_t s_timer;
bool s_install_req = false;

void set_error(const char *fmt, const char *arg = "")
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snprintf(s_info.error, sizeof(s_info.error), fmt, arg);
    s_info.state = ST_ERROR;
    xSemaphoreGive(s_mtx);
    ESP_LOGW(TAG, "%s", s_info.error);
}

/* "1.6.10" > "1.6.9"? */
int cmp_version(const char *a, const char *b)
{
    if (*a == 'v' || *a == 'V') a++;
    if (*b == 'v' || *b == 'V') b++;
    for (int i = 0; i < 4; i++) {
        const long x = strtol(a, const_cast<char **>(&a), 10);
        const long y = strtol(b, const_cast<char **>(&b), 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
        if (!*a && !*b) break;
    }
    return 0;
}

bool ends_with(const char *s, const char *suffix)
{
    const size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcasecmp(s + n - m, suffix) == 0;
}

void do_check()
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_info.state = ST_CHECKING;
    s_info.error[0] = 0;
    xSemaphoreGive(s_mtx);

    esp_http_client_config_t cfg = {};
    cfg.url = kApi;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = 15000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 1024;
    cfg.user_agent = kUserAgent;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        set_error("Kein Speicher für die Abfrage");
        return;
    }
    esp_http_client_set_header(h, "Accept", "application/vnd.github+json");
    const size_t cap = 96 * 1024;
    char *buf = static_cast<char *>(heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) buf = static_cast<char *>(malloc(cap + 1));
    if (!buf) {
        esp_http_client_cleanup(h);
        set_error("Kein Speicher für die Antwort");
        return;
    }
    size_t len = 0;
    esp_err_t err = esp_http_client_open(h, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(h);
        const int status = esp_http_client_get_status_code(h);
        if (status != 200) {
            char st[16];
            snprintf(st, sizeof(st), "%d", status);
            esp_http_client_close(h);
            esp_http_client_cleanup(h);
            free(buf);
            set_error(status == 404 ? "Noch kein Release auf GitHub gefunden (Antwort %s)"
                                    : "GitHub antwortet mit Fehler %s", st);
            return;
        }
        while (len < cap) {
            const int r = esp_http_client_read(h, buf + len, cap - len);
            if (r <= 0) break;
            len += r;
        }
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    if (err != ESP_OK || len == 0) {
        free(buf);
        set_error("GitHub nicht erreichbar (%s) – Internetverbindung prüfen", esp_err_to_name(err));
        return;
    }
    buf[len] = 0;
    cJSON *o = cJSON_Parse(buf);
    free(buf);
    if (!o) {
        set_error("Antwort von GitHub unvollständig");
        return;
    }
    const cJSON *tag = cJSON_GetObjectItemCaseSensitive(o, "tag_name");
    const cJSON *body = cJSON_GetObjectItemCaseSensitive(o, "body");
    const cJSON *assets = cJSON_GetObjectItemCaseSensitive(o, "assets");
    const char *url = nullptr, *asset = nullptr;
    const cJSON *a;
    cJSON_ArrayForEach(a, assets)
    {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(a, "name");
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(a, "browser_download_url");
        if (cJSON_IsString(n) && cJSON_IsString(u) && strncmp(n->valuestring, "timmerflotte_bridge", 19) == 0 &&
            ends_with(n->valuestring, ".bin")) {
            url = u->valuestring;
            asset = n->valuestring;
            break;
        }
    }
    if (!cJSON_IsString(tag) || !url) {
        cJSON_Delete(o);
        set_error("Im neuesten Release fehlt die Firmware-Datei");
        return;
    }
    const esp_app_desc_t *cur = esp_app_get_description();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const char *t = tag->valuestring;
    strlcpy(s_info.latest, (*t == 'v' || *t == 'V') ? t + 1 : t, sizeof(s_info.latest));
    strlcpy(s_info.url, url, sizeof(s_info.url));
    strlcpy(s_info.asset, asset, sizeof(s_info.asset));
    strlcpy(s_info.notes, cJSON_IsString(body) ? body->valuestring : "", sizeof(s_info.notes));
    s_info.available = cmp_version(s_info.latest, cur->version) > 0;
    s_info.checked = time(nullptr);
    s_info.state = ST_IDLE;
    xSemaphoreGive(s_mtx);
    cJSON_Delete(o);
    ESP_LOGI(TAG, "Neueste Version %s, installiert %s%s", s_info.latest, cur->version,
             s_info.available ? " – Update verfügbar" : "");
}

void restart_cb(void *) { esp_restart(); }

void do_install()
{
    char url[sizeof(s_info.url)];
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    strlcpy(url, s_info.url, sizeof(url));
    s_info.state = ST_DOWNLOADING;
    s_info.progress = 0;
    s_info.error[0] = 0;
    xSemaphoreGive(s_mtx);

    esp_http_client_config_t http = {};
    http.url = url;
    http.crt_bundle_attach = esp_crt_bundle_attach;
    http.timeout_ms = 20000;
    http.buffer_size = 4096;     // GitHub leitet mit langer Location-Zeile weiter
    http.buffer_size_tx = 4096;
    http.user_agent = kUserAgent;
    http.keep_alive_enable = true;
    esp_https_ota_config_t ota = {};
    ota.http_config = &http;

    esp_https_ota_handle_t oh = nullptr;
    esp_err_t err = esp_https_ota_begin(&ota, &oh);
    if (err != ESP_OK) {
        set_error("Download konnte nicht starten (%s)", esp_err_to_name(err));
        return;
    }
    esp_app_desc_t desc;
    if (esp_https_ota_get_img_desc(oh, &desc) != ESP_OK ||
        strcmp(desc.project_name, esp_app_get_description()->project_name) != 0) {
        esp_https_ota_abort(oh);
        set_error("Die Datei ist keine Bridge-Firmware");
        return;
    }
    const int total = esp_https_ota_get_image_size(oh);
    while (true) {
        err = esp_https_ota_perform(oh);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        const int got = esp_https_ota_get_image_len_read(oh);
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_info.size = total;
        s_info.progress = total > 0 ? got * 100 / total : 0;
        xSemaphoreGive(s_mtx);
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(oh)) {
        esp_https_ota_abort(oh);
        set_error("Download abgebrochen (%s)", esp_err_to_name(err));
        return;
    }
    err = esp_https_ota_finish(oh);
    if (err != ESP_OK) {
        set_error(err == ESP_ERR_OTA_VALIDATE_FAILED ? "Firmware beschädigt (%s)" : "Installation fehlgeschlagen (%s)",
                  esp_err_to_name(err));
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_info.state = ST_DONE;
    s_info.progress = 100;
    xSemaphoreGive(s_mtx);
    ESP_LOGI(TAG, "Version %s installiert – Neustart", desc.version);
    static esp_timer_handle_t t;
    const esp_timer_create_args_t args = {.callback = restart_cb, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK,
                                          .name = "ota_rst", .skip_unhandled_events = false};
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_once(t, 2000 * 1000);
    }
}

void task(void *)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        bool install;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        install = s_install_req;
        s_install_req = false;
        xSemaphoreGive(s_mtx);
        if (install) {
            do_install();
        } else {
            do_check();
        }
    }
}

void timer_cb(void *)
{
    online_update_check_now();
}

} // namespace

void online_update_init()
{
    if (s_task) {
        return;
    }
    s_mtx = xSemaphoreCreateMutex();
    memset(&s_info, 0, sizeof(s_info));
    xTaskCreate(task, "online_upd", 8192, nullptr, 3, &s_task);
    // erste Prüfung 60 s nach dem Start (WLAN/Uhrzeit stehen dann), danach alle 12 Stunden
    const esp_timer_create_args_t args = {.callback = timer_cb, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK,
                                          .name = "upd_chk", .skip_unhandled_events = true};
    if (esp_timer_create(&args, &s_timer) == ESP_OK) {
        esp_timer_start_once(s_timer, 60ULL * 1000 * 1000);
    }
}

void online_update_check_now()
{
    if (!s_task) return;
    // nach der ersten Prüfung im 12-Stunden-Takt weiter
    if (s_timer && !esp_timer_is_active(s_timer)) {
        esp_timer_start_periodic(s_timer, 12ULL * 3600 * 1000 * 1000);
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const bool busy = s_info.state == ST_CHECKING || s_info.state == ST_DOWNLOADING || s_info.state == ST_DONE;
    xSemaphoreGive(s_mtx);
    if (!busy) xTaskNotifyGive(s_task);
}

esp_err_t online_update_install(char *err, size_t err_len)
{
    if (!s_task) {
        snprintf(err, err_len, "Online-Update nicht bereit");
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_ota_get_next_update_partition(nullptr)) {
        snprintf(err, err_len, "Kein Update-Platz – einmalig per USB flashen");
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    esp_err_t r = ESP_OK;
    if (s_info.state == ST_CHECKING || s_info.state == ST_DOWNLOADING || s_info.state == ST_DONE) {
        snprintf(err, err_len, "Läuft bereits");
        r = ESP_ERR_INVALID_STATE;
    } else if (!s_info.url[0]) {
        snprintf(err, err_len, "Bitte zuerst nach Updates suchen");
        r = ESP_ERR_INVALID_STATE;
    } else {
        s_install_req = true;
    }
    xSemaphoreGive(s_mtx);
    if (r == ESP_OK) xTaskNotifyGive(s_task);
    return r;
}

char *online_update_json()
{
    static const char *const kState[] = {"idle", "checking", "downloading", "done", "error"};
    cJSON *o = cJSON_CreateObject();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cJSON_AddStringToObject(o, "current", esp_app_get_description()->version);
    cJSON_AddStringToObject(o, "latest", s_info.latest);
    cJSON_AddBoolToObject(o, "available", s_info.available);
    cJSON_AddStringToObject(o, "asset", s_info.asset);
    cJSON_AddStringToObject(o, "notes", s_info.notes);
    cJSON_AddStringToObject(o, "state", kState[s_info.state]);
    cJSON_AddStringToObject(o, "error", s_info.error);
    cJSON_AddNumberToObject(o, "progress", s_info.progress);
    cJSON_AddNumberToObject(o, "checked", static_cast<double>(s_info.checked));
    xSemaphoreGive(s_mtx);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
