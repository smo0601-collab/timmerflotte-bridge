/*
 * Benachrichtigungen (E-Mail und „Aktion“ = HTTP-Aufruf, z. B. Wordclock)
 *
 * Regeln je Sensortyp:
 *   TIMMERFLOTTE  Luftfeuchte hoch/niedrig, Temperatur hoch/niedrig (mit Mindestdauer)
 *   KLIPPBOK      Wasser erkannt (sofort)
 *   MYGGBETT      Tür/Fenster länger offen als X min (0 = sofort)
 *   alle          Batterie schwach, Sensor meldet sich nicht
 *
 * Jede Regel hat zwei Kanäle (E-Mail, Aktion), jeder Sensor kann je Kanal abgewählt werden.
 * Geprüft wird jede Minute und sofort, wenn ein Wasser-/Türsensor seinen Zustand ändert.
 */
#include "alerts.h"
#include "delivery_queue.h"
#include "sensor_manager.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <mdns.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <nvs.h>

static const char *TAG = "alerts";

void app_publish_name(); // app_main.cpp

namespace {

enum rule_t { R_HUM_HIGH, R_HUM_LOW, R_TEMP_HIGH, R_TEMP_LOW, R_BATT, R_OFFLINE, R_LEAK, R_DOOR, R_COUNT };

/* JSON-Schlüssel je Regel ("<key>_mail", "<key>_act"; früher "<key>_on") */
const char *const kRuleKey[R_COUNT] = {"hum_high", "hum_low", "temp_high", "temp_low",
                                       "batt",     "offline", "leak",      "door"};
/* Lange Bezeichnung (E-Mail) und kurze (Platzhalter {what}, z. B. Laufschrift) */
const char *const kRuleLong[R_COUNT] = {"Luftfeuchte hoch",  "Luftfeuchte niedrig",      "Temperatur hoch",
                                        "Temperatur niedrig", "Batterie schwach",        "Sensor meldet sich nicht",
                                        "WASSER ERKANNT",     "Tür/Fenster offen"};
const char *const kRuleShort[R_COUNT] = {"Feuchte hoch", "Feuchte niedrig", "Warm",  "Kalt",
                                         "Batterie",     "Stumm",           "Leck", "Offen"};

constexpr int kMaxExcl = TF_MAX_NODES;

struct wc_txt_t {
    uint64_t id;
    char on[64];
    char off[64];
};

struct cfg_t {
    // Kanal E-Mail
    bool enabled;
    char host[64];
    int port;
    char user[96];
    char pass[96];
    char from[96];
    char to[192];
    double repeat_h;
    bool clear_mail;
    // Grenzwerte
    double hum_high, hum_low, temp_high, temp_low;
    int delay_min;
    double batt_low;
    double offline_h;
    int door_min;
    // Regel -> Kanäle
    bool mail[R_COUNT];
    bool act[R_COUNT];
    // Kanal Aktion: Wordclock
    bool wc_on;
    char wc_host[64];
    char wc_pass[64];
    bool wc_word;          // Extra-Wort (z. B. ALARM) einschalten, solange ein Alarm besteht
    char wc_wordname[24];
    char wc_col_on[8];     // Hex ohne #
    char wc_col_off[8];
    int wc_passes;
    char wc_rule_on[R_COUNT][64];  // Standardtext je Meldung, Platzhalter {name} {what} {value}
    char wc_rule_off[R_COUNT][64];
    wc_txt_t wc_txt[TF_MAX_NODES];
    int wc_txt_n;
    // Kanal Aktion: weitere URLs (eine pro Zeile)
    char hook_on[600];
    char hook_off[600];
    int hook_repeat_min;
    // Sensoren, die je Kanal ausgenommen sind
    uint64_t nomail[kMaxExcl];
    int nomail_n;
    uint64_t noact[kMaxExcl];
    int noact_n;
};

struct rstate_t {
    int64_t since_s;     // Bedingung erfüllt seit (0 = nein)
    bool active;         // Alarm ausgelöst
    bool act;            // Aktion für diesen Alarm ausgeführt
    int64_t last_sent_s; // letzte Mail
    time_t started;      // Uhrzeit des Alarms (für die Anzeige)
};

struct nstate_t {
    uint64_t node_id;
    char name[TF_NAME_LEN];
    rstate_t r[R_COUNT];
};


cfg_t *s_cfg; // im PSRAM
SemaphoreHandle_t s_mtx;
TaskHandle_t s_task;
nstate_t s_state[TF_MAX_NODES];
char s_status[192] = "Noch keine Mail versendet.";
char s_hook_status[192] = "";
char s_wc_status[192] = "";
int64_t s_hook_last_s = 0;
delivery_queue_t s_queue;      // Aufträge im PSRAM, Zugriff nur mit s_mtx
TaskHandle_t s_send_task;
int s_n_act = 0;               // laufende Alarme mit Aktion

void set_defaults(cfg_t &c)
{
    memset(&c, 0, sizeof(c));
    c.port = 465;
    c.repeat_h = 12;
    c.clear_mail = true;
    c.hum_high = 65;
    c.hum_low = 35;
    c.temp_high = 28;
    c.temp_low = 12;
    c.delay_min = 30;
    c.batt_low = 15;
    c.offline_h = 2;
    c.door_min = 10;
    c.mail[R_HUM_HIGH] = true;
    c.mail[R_BATT] = true;
    c.mail[R_OFFLINE] = true;
    c.mail[R_LEAK] = true;
    c.act[R_LEAK] = true;
    strlcpy(c.wc_wordname, "ALARM", sizeof(c.wc_wordname));
    c.wc_word = true;
    strlcpy(c.wc_col_on, "FF0000", sizeof(c.wc_col_on));
    strlcpy(c.wc_col_off, "00C800", sizeof(c.wc_col_off));
    c.wc_passes = 3;
    static const char *const kOn[R_COUNT] = {
        "{name}: Luftfeuchte {value} - lüften!", "{name}: Luft zu trocken ({value})",
        "{name}: zu warm ({value})",             "{name}: zu kalt ({value})",
        "{name}: Batterie schwach ({value})",    "{name} meldet sich nicht",
        "Leck {name}!",                          "{name} offen"};
    static const char *const kOff[R_COUNT] = {
        "{name}: Luftfeuchte wieder ok ({value})", "{name}: Luftfeuchte wieder ok ({value})",
        "{name}: Temperatur wieder ok ({value})",  "{name}: Temperatur wieder ok ({value})",
        "{name}: Batterie ok",                     "{name} meldet sich wieder",
        "{name}: trocken - Leck behoben",          "{name} geschlossen"};
    for (int r = 0; r < R_COUNT; r++) {
        strlcpy(c.wc_rule_on[r], kOn[r], sizeof(c.wc_rule_on[r]));
        strlcpy(c.wc_rule_off[r], kOff[r], sizeof(c.wc_rule_off[r]));
    }
}

const wc_txt_t *wc_txt_for(const cfg_t &c, uint64_t id)
{
    for (int i = 0; i < c.wc_txt_n; i++) {
        if (c.wc_txt[i].id == id) return &c.wc_txt[i];
    }
    return nullptr;
}

void hex_color(char *dst, size_t len, const char *src, const char *def)
{
    const char *p = src[0] == '#' ? src + 1 : src;
    bool ok = strlen(p) == 6;
    for (int i = 0; ok && i < 6; i++) ok = isxdigit(static_cast<unsigned char>(p[i]));
    char buf[8];
    strlcpy(buf, ok ? p : def, sizeof(buf));
    for (char *q = buf; *q; q++) *q = toupper(static_cast<unsigned char>(*q));
    strlcpy(dst, buf, len);
}

bool in_list(const uint64_t *list, int n, uint64_t id)
{
    for (int i = 0; i < n; i++) {
        if (list[i] == id) return true;
    }
    return false;
}

/* ------------------------------------------------------ JSON <-> cfg */

void get_str(cJSON *o, const char *k, char *dst, size_t len)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsString(i)) {
        strlcpy(dst, i->valuestring, len);
    }
}

bool get_bool(cJSON *o, const char *k, bool &dst)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsBool(i)) {
        dst = cJSON_IsTrue(i);
        return true;
    }
    return false;
}

void get_num(cJSON *o, const char *k, double &dst)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(i)) {
        dst = i->valuedouble;
    }
}

bool get_int(cJSON *o, const char *k, int &dst)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(i)) {
        dst = i->valueint;
        return true;
    }
    return false;
}

void get_ids(cJSON *o, const char *k, uint64_t *list, int &n)
{
    cJSON *a = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!cJSON_IsArray(a)) {
        return;
    }
    n = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, a)
    {
        if (cJSON_IsString(it) && n < kMaxExcl) {
            uint64_t id = strtoull(it->valuestring, nullptr, 16);
            if (id) list[n++] = id;
        }
    }
}

void add_ids(cJSON *o, const char *k, const uint64_t *list, int n)
{
    cJSON *a = cJSON_AddArrayToObject(o, k);
    for (int i = 0; i < n; i++) {
        char id[20];
        snprintf(id, sizeof(id), "%" PRIX64, list[i]);
        cJSON_AddItemToArray(a, cJSON_CreateString(id));
    }
}

void url_decode(char *s);

/* Entfernt Zeilen, die die Wordclock (host) per /api/extra oder /api/scroll aufrufen. */
void strip_wc_lines(char *list, size_t len, const char *host)
{
    char out[600] = "";
    const char *p = list;
    while (*p) {
        size_t n = strcspn(p, "\r\n");
        char line[512];
        if (n < sizeof(line)) {
            memcpy(line, p, n);
            line[n] = 0;
            const bool wc = strstr(line, host) && (strstr(line, "/api/extra") || strstr(line, "/api/scroll"));
            if (!wc && line[0]) {
                if (out[0]) strlcat(out, "\n", sizeof(out));
                strlcat(out, line, sizeof(out));
            }
        }
        p += n;
        while (*p == '\r' || *p == '\n') p++;
    }
    strlcpy(list, out, len);
}

/* v1.4/1.5: Wordclock-Vorlage aus den Adressen in die neuen Wordclock-Felder übernehmen */
void migrate_wc(cfg_t &c)
{
    const char *u = strstr(c.hook_on, "/api/extra?n=ALARM");
    if (!u) return;
    const char *start = u;
    while (start > c.hook_on && start[-1] != '\n' && start[-1] != '\r') start--;
    const char *auth = strstr(start, "://");
    if (!auth || auth > u) return;
    auth += 3;
    char hostport[128];
    const size_t hl = static_cast<size_t>(u - auth);
    if (hl == 0 || hl >= sizeof(hostport)) return;
    memcpy(hostport, auth, hl);
    hostport[hl] = 0;
    char *at = strrchr(hostport, '@');
    char *host = hostport;
    if (at) {
        *at = 0;
        host = at + 1;
        char *colon = strchr(hostport, ':');
        if (colon) {
            strlcpy(c.wc_pass, colon + 1, sizeof(c.wc_pass));
            url_decode(c.wc_pass);
        }
    }
    strlcpy(c.wc_host, host, sizeof(c.wc_host));
    c.wc_on = true;
    strip_wc_lines(c.hook_on, sizeof(c.hook_on), host);
    strip_wc_lines(c.hook_off, sizeof(c.hook_off), host);
    ESP_LOGI(TAG, "Wordclock-Einstellungen übernommen: %s", host);
}

void cfg_from_json(cJSON *o, cfg_t &c, bool with_pass)
{
    get_bool(o, "enabled", c.enabled);
    get_str(o, "host", c.host, sizeof(c.host));
    get_int(o, "port", c.port);
    get_str(o, "user", c.user, sizeof(c.user));
    if (with_pass) {
        get_str(o, "pass", c.pass, sizeof(c.pass));
    }
    get_str(o, "from", c.from, sizeof(c.from));
    get_str(o, "to", c.to, sizeof(c.to));
    get_num(o, "repeat_h", c.repeat_h);
    get_bool(o, "clear_mail", c.clear_mail);
    get_num(o, "hum_high", c.hum_high);
    get_num(o, "hum_low", c.hum_low);
    get_num(o, "temp_high", c.temp_high);
    get_num(o, "temp_low", c.temp_low);
    get_int(o, "delay_min", c.delay_min);
    get_num(o, "batt_low", c.batt_low);
    get_num(o, "offline_h", c.offline_h);
    get_int(o, "door_min", c.door_min);
    get_str(o, "hook_on", c.hook_on, sizeof(c.hook_on));
    get_str(o, "hook_off", c.hook_off, sizeof(c.hook_off));
    get_int(o, "hook_repeat_min", c.hook_repeat_min);
    get_bool(o, "wc_on", c.wc_on);
    get_str(o, "wc_host", c.wc_host, sizeof(c.wc_host));
    if (with_pass) {
        get_str(o, "wc_pass", c.wc_pass, sizeof(c.wc_pass));
    }
    get_bool(o, "wc_word", c.wc_word);
    get_str(o, "wc_wordname", c.wc_wordname, sizeof(c.wc_wordname));
    char col[16] = "";
    get_str(o, "wc_col_on", col, sizeof(col));
    if (col[0]) hex_color(c.wc_col_on, sizeof(c.wc_col_on), col, "FF0000");
    col[0] = 0;
    get_str(o, "wc_col_off", col, sizeof(col));
    if (col[0]) hex_color(c.wc_col_off, sizeof(c.wc_col_off), col, "00C800");
    get_int(o, "wc_passes", c.wc_passes);
    for (int r = 0; r < R_COUNT; r++) {
        char k[32];
        snprintf(k, sizeof(k), "wc_%s_on", kRuleKey[r]);
        get_str(o, k, c.wc_rule_on[r], sizeof(c.wc_rule_on[r]));
        snprintf(k, sizeof(k), "wc_%s_off", kRuleKey[r]);
        get_str(o, k, c.wc_rule_off[r], sizeof(c.wc_rule_off[r]));
    }
    cJSON *wt = cJSON_GetObjectItemCaseSensitive(o, "wc_txt");
    if (cJSON_IsArray(wt)) {
        c.wc_txt_n = 0;
        cJSON *it;
        cJSON_ArrayForEach(it, wt)
        {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
            if (!cJSON_IsString(id) || c.wc_txt_n >= TF_MAX_NODES) continue;
            wc_txt_t &t = c.wc_txt[c.wc_txt_n];
            memset(&t, 0, sizeof(t));
            t.id = strtoull(id->valuestring, nullptr, 16);
            get_str(it, "on", t.on, sizeof(t.on));
            get_str(it, "off", t.off, sizeof(t.off));
            if (t.id && (t.on[0] || t.off[0])) c.wc_txt_n++;
        }
    }
    if (!cJSON_GetObjectItemCaseSensitive(o, "wc_on") && with_pass) {
        migrate_wc(c);
    }
    get_ids(o, "nomail", c.nomail, c.nomail_n);
    get_ids(o, "noact", c.noact, c.noact_n);

    // Übernahme der Einstellungen bis v1.4 ("<regel>_on" + "hook_mask")
    int hook_mask = 1 << R_LEAK;
    get_int(o, "hook_mask", hook_mask);
    for (int r = 0; r < R_COUNT; r++) {
        char k[24];
        snprintf(k, sizeof(k), "%s_mail", kRuleKey[r]);
        const bool has_new = get_bool(o, k, c.mail[r]);
        snprintf(k, sizeof(k), "%s_act", kRuleKey[r]);
        get_bool(o, k, c.act[r]);
        if (!has_new) {
            bool on = false;
            snprintf(k, sizeof(k), "%s_on", kRuleKey[r]);
            if (get_bool(o, k, on)) {
                c.mail[r] = on;
                c.act[r] = on && (hook_mask & (1 << r));
            }
        }
    }
}

cJSON *cfg_to_json(const cfg_t &c, bool with_pass)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", c.enabled);
    cJSON_AddStringToObject(o, "host", c.host);
    cJSON_AddNumberToObject(o, "port", c.port);
    cJSON_AddStringToObject(o, "user", c.user);
    if (with_pass) {
        cJSON_AddStringToObject(o, "pass", c.pass);
    } else {
        cJSON_AddBoolToObject(o, "pass_set", c.pass[0] != 0);
    }
    cJSON_AddStringToObject(o, "from", c.from);
    cJSON_AddStringToObject(o, "to", c.to);
    cJSON_AddNumberToObject(o, "repeat_h", c.repeat_h);
    cJSON_AddBoolToObject(o, "clear_mail", c.clear_mail);
    cJSON_AddNumberToObject(o, "hum_high", c.hum_high);
    cJSON_AddNumberToObject(o, "hum_low", c.hum_low);
    cJSON_AddNumberToObject(o, "temp_high", c.temp_high);
    cJSON_AddNumberToObject(o, "temp_low", c.temp_low);
    cJSON_AddNumberToObject(o, "delay_min", c.delay_min);
    cJSON_AddNumberToObject(o, "batt_low", c.batt_low);
    cJSON_AddNumberToObject(o, "offline_h", c.offline_h);
    cJSON_AddNumberToObject(o, "door_min", c.door_min);
    for (int r = 0; r < R_COUNT; r++) {
        char k[24];
        snprintf(k, sizeof(k), "%s_mail", kRuleKey[r]);
        cJSON_AddBoolToObject(o, k, c.mail[r]);
        snprintf(k, sizeof(k), "%s_act", kRuleKey[r]);
        cJSON_AddBoolToObject(o, k, c.act[r]);
    }
    cJSON_AddStringToObject(o, "hook_on", c.hook_on);
    cJSON_AddStringToObject(o, "hook_off", c.hook_off);
    cJSON_AddNumberToObject(o, "hook_repeat_min", c.hook_repeat_min);
    cJSON_AddBoolToObject(o, "wc_on", c.wc_on);
    cJSON_AddStringToObject(o, "wc_host", c.wc_host);
    if (with_pass) {
        cJSON_AddStringToObject(o, "wc_pass", c.wc_pass);
    } else {
        cJSON_AddBoolToObject(o, "wc_pass_set", c.wc_pass[0] != 0);
    }
    cJSON_AddBoolToObject(o, "wc_word", c.wc_word);
    cJSON_AddStringToObject(o, "wc_wordname", c.wc_wordname);
    cJSON_AddStringToObject(o, "wc_col_on", c.wc_col_on);
    cJSON_AddStringToObject(o, "wc_col_off", c.wc_col_off);
    cJSON_AddNumberToObject(o, "wc_passes", c.wc_passes);
    for (int r = 0; r < R_COUNT; r++) {
        char k[32];
        snprintf(k, sizeof(k), "wc_%s_on", kRuleKey[r]);
        cJSON_AddStringToObject(o, k, c.wc_rule_on[r]);
        snprintf(k, sizeof(k), "wc_%s_off", kRuleKey[r]);
        cJSON_AddStringToObject(o, k, c.wc_rule_off[r]);
    }
    cJSON *wt = cJSON_AddArrayToObject(o, "wc_txt");
    for (int i = 0; i < c.wc_txt_n; i++) {
        cJSON *e = cJSON_CreateObject();
        char id[20];
        snprintf(id, sizeof(id), "%" PRIX64, c.wc_txt[i].id);
        cJSON_AddStringToObject(e, "id", id);
        cJSON_AddStringToObject(e, "on", c.wc_txt[i].on);
        cJSON_AddStringToObject(e, "off", c.wc_txt[i].off);
        cJSON_AddItemToArray(wt, e);
    }
    add_ids(o, "nomail", c.nomail, c.nomail_n);
    add_ids(o, "noact", c.noact, c.noact_n);
    return o;
}

void load_cfg()
{
    set_defaults(*s_cfg);
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    // ab v1.5 als Blob ("alertcfgb", beliebig lang), davor als String ("alertcfg", max. 4000 Zeichen)
    char *buf = nullptr;
    size_t len = 0;
    if (nvs_get_blob(h, "alertcfgb", nullptr, &len) == ESP_OK && len > 0) {
        buf = static_cast<char *>(calloc(1, len + 1));
        if (buf && nvs_get_blob(h, "alertcfgb", buf, &len) != ESP_OK) {
            free(buf);
            buf = nullptr;
        }
    } else if (nvs_get_str(h, "alertcfg", nullptr, &len) == ESP_OK && len > 0) {
        buf = static_cast<char *>(calloc(1, len + 1));
        if (buf && nvs_get_str(h, "alertcfg", buf, &len) != ESP_OK) {
            free(buf);
            buf = nullptr;
        }
    }
    if (buf) {
        cJSON *o = cJSON_Parse(buf);
        if (o) {
            cfg_from_json(o, *s_cfg, true);
            cJSON_Delete(o);
        }
        free(buf);
    }
    nvs_close(h);
}

esp_err_t store_cfg(const cfg_t &c)
{
    cJSON *o = cfg_to_json(c, true);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) {
        return ESP_ERR_NO_MEM;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open("tfbridge", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "alertcfgb", s, strlen(s));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    cJSON_free(s);
    return err;
}

/* -------------------------------------------------------------- SMTP */

bool tls_write_all(esp_tls_t *tls, const char *data, size_t len)
{
    size_t done = 0;
    while (done < len) {
        int r = esp_tls_conn_write(tls, data + done, len - done);
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        done += r;
    }
    return true;
}

/* Liest eine (ggf. mehrzeilige) SMTP-Antwort und liefert den Statuscode. */
int smtp_read(esp_tls_t *tls, char *last, size_t last_len)
{
    const int64_t deadline = esp_timer_get_time() + 30LL * 1000000; // nie endlos warten
    char buf[512];
    size_t used = 0;
    while (true) {
        int r = esp_tls_conn_read(tls, buf + used, sizeof(buf) - 1 - used);
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (esp_timer_get_time() > deadline) {
                return -1;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (r <= 0) {
            return -1;
        }
        used += r;
        buf[used] = 0;
        if (used >= 2 && buf[used - 2] == '\r' && buf[used - 1] == '\n') {
            char *end = buf + used - 2;
            char *ls = end;
            while (ls > buf && *(ls - 1) != '\n') {
                ls--;
            }
            if (end - ls >= 3 && (end - ls == 3 || ls[3] == ' ')) {
                *end = 0;
                strlcpy(last, ls, last_len);
                return atoi(ls);
            }
        }
        if (used >= sizeof(buf) - 1) { // lange EHLO-Liste: älteren Teil verwerfen
            char *nl = strrchr(buf, '\n');
            size_t keep = nl ? used - (nl + 1 - buf) : 0;
            memmove(buf, buf + used - keep, keep);
            used = keep;
        }
    }
}

bool smtp_cmd(esp_tls_t *tls, const char *cmd, int expect, const char *step, char *err, size_t err_len)
{
    if (cmd && !tls_write_all(tls, cmd, strlen(cmd))) {
        snprintf(err, err_len, "Verbindung abgebrochen (%s)", step);
        return false;
    }
    char last[128] = {0};
    int code = smtp_read(tls, last, sizeof(last));
    if (code / 100 != expect / 100) {
        snprintf(err, err_len, "Server-Antwort bei %s: %s", step, code < 0 ? "keine" : last);
        return false;
    }
    return true;
}

void b64(const char *in, char *out, size_t out_len)
{
    size_t olen = 0;
    mbedtls_base64_encode(reinterpret_cast<unsigned char *>(out), out_len - 1, &olen,
                          reinterpret_cast<const unsigned char *>(in), strlen(in));
    out[olen] = 0;
}

bool smtp_send(const cfg_t &c, const mail_t &m, char *err, size_t err_len)
{
    if (!c.host[0] || !c.from[0] || !c.to[0]) {
        snprintf(err, err_len, "Server, Absender und Empfänger müssen ausgefüllt sein.");
        return false;
    }
    esp_tls_cfg_t tcfg = {};
    tcfg.crt_bundle_attach = esp_crt_bundle_attach;
    tcfg.timeout_ms = 15000;
    esp_tls_t *tls = esp_tls_init();
    if (!tls) {
        snprintf(err, err_len, "Kein Speicher für TLS");
        return false;
    }
    bool ok = false;
    char line[400];
    char enc[200];
    do {
        if (esp_tls_conn_new_sync(c.host, strlen(c.host), c.port, &tcfg, tls) != 1) {
            snprintf(err, err_len, "Keine TLS-Verbindung zu %s:%d (Server/Port prüfen, nur SSL/TLS-Port 465)",
                     c.host, c.port);
            break;
        }
        int fd = -1;
        if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
            struct timeval tv = {15, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        if (!smtp_cmd(tls, nullptr, 220, "Begrüßung", err, err_len)) break;
        if (!smtp_cmd(tls, "EHLO timmerflotte-bridge\r\n", 250, "EHLO", err, err_len)) break;
        if (c.user[0]) {
            if (!smtp_cmd(tls, "AUTH LOGIN\r\n", 334, "AUTH", err, err_len)) break;
            b64(c.user, enc, sizeof(enc));
            snprintf(line, sizeof(line), "%s\r\n", enc);
            if (!smtp_cmd(tls, line, 334, "Benutzername", err, err_len)) break;
            b64(c.pass, enc, sizeof(enc));
            snprintf(line, sizeof(line), "%s\r\n", enc);
            if (!smtp_cmd(tls, line, 235, "Anmeldung (Benutzer/Passwort)", err, err_len)) break;
        }
        snprintf(line, sizeof(line), "MAIL FROM:<%s>\r\n", c.from);
        if (!smtp_cmd(tls, line, 250, "Absender", err, err_len)) break;

        char to[sizeof(c.to)];
        strlcpy(to, c.to, sizeof(to));
        bool rcpt_ok = true;
        for (char *save = nullptr, *tok = strtok_r(to, ",; ", &save); tok; tok = strtok_r(nullptr, ",; ", &save)) {
            snprintf(line, sizeof(line), "RCPT TO:<%s>\r\n", tok);
            if (!smtp_cmd(tls, line, 250, "Empfänger", err, err_len)) {
                rcpt_ok = false;
                break;
            }
        }
        if (!rcpt_ok) break;
        if (!smtp_cmd(tls, "DATA\r\n", 354, "DATA", err, err_len)) break;

        char date[64];
        time_t now = time(nullptr);
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S %z", &tm);
        b64(m.subject, enc, sizeof(enc));
        char *msg = static_cast<char *>(malloc(2048));
        if (!msg) {
            snprintf(err, err_len, "Kein Speicher");
            break;
        }
        int n = snprintf(msg, 2048,
                         "From: Raumklima <%s>\r\nTo: %s\r\nSubject: =?UTF-8?B?%s?=\r\nDate: %s\r\n"
                         "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=UTF-8\r\n"
                         "Content-Transfer-Encoding: 8bit\r\n\r\n",
                         c.from, c.to, enc, date);
        // Text mit CRLF-Zeilenenden, Punkt am Zeilenanfang verdoppeln
        bool bol = true;
        for (const char *p = m.body; *p && n < 2040; p++) {
            if (bol && *p == '.') msg[n++] = '.';
            if (*p == '\n') {
                msg[n++] = '\r';
                msg[n++] = '\n';
                bol = true;
            } else {
                msg[n++] = *p;
                bol = false;
            }
        }
        msg[n] = 0;
        bool sent = tls_write_all(tls, msg, n);
        free(msg);
        if (!sent) {
            snprintf(err, err_len, "Verbindung beim Senden abgebrochen");
            break;
        }
        if (!smtp_cmd(tls, "\r\n.\r\n", 250, "Nachricht", err, err_len)) break;
        tls_write_all(tls, "QUIT\r\n", 6);
        ok = true;
    } while (false);
    esp_tls_conn_destroy(tls);
    return ok;
}

/* ------------------------------------------------------ Auswertung */

void bridge_url(char *out, size_t len)
{
    esp_netif_ip_info_t ip = {};
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr) {
        snprintf(out, len, "http://" IPSTR "/", IP2STR(&ip.ip));
    } else {
        strlcpy(out, "(Adresse unbekannt)", len);
    }
}

bool send_mail_now(const cfg_t &c, const mail_t &m, bool test)
{
    char err[160] = {0};
    const bool ok = smtp_send(c, m, err, sizeof(err));
    char when[32];
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(when, sizeof(when), "%d.%m. %H:%M", &tm);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (ok) {
        snprintf(s_status, sizeof(s_status), "%s – gesendet: %s", when, m.subject);
    } else {
        snprintf(s_status, sizeof(s_status), "%s – FEHLER: %s%s", when, err,
                 test ? "" : " – wird automatisch wiederholt");
    }
    xSemaphoreGive(s_mtx);
    if (ok) {
        ESP_LOGI(TAG, "Mail gesendet: %s", m.subject);
    } else {
        ESP_LOGE(TAG, "Mail fehlgeschlagen: %s", err);
    }
    return ok;
}

int64_t mono_s() { return esp_timer_get_time() / 1000000; }

void wake_sender()
{
    if (s_send_task) xTaskNotifyGive(s_send_task);
}

void queue_mail(const mail_t &m, uint64_t id, uint8_t rule, bool test = false)
{
    char when[32];
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(when, sizeof(when), "%d.%m.%Y %H:%M", &tm);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    job_t *j = s_queue.add(JOB_MAIL, id, rule, mono_s());
    j->test = test;
    j->mail = m;
    if (!test && now > 1700000000) { // Zeitpunkt des Ereignisses – die Mail kann später ankommen
        const size_t l = strlen(j->mail.body);
        snprintf(j->mail.body + l, sizeof(j->mail.body) - l, "\nZeitpunkt: %s Uhr", when);
    }
    xSemaphoreGive(s_mtx);
    wake_sender();
}

void queue_action(job_kind_t kind, uint64_t id, uint8_t rule, const char *name, const char *what, const char *value,
                  bool test = false)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    job_t *j = s_queue.add(kind, id, rule, mono_s());
    j->test = test;
    strlcpy(j->name, name, sizeof(j->name));
    strlcpy(j->what, what, sizeof(j->what));
    strlcpy(j->value, value, sizeof(j->value));
    xSemaphoreGive(s_mtx);
    wake_sender();
}

nstate_t *state_for(uint64_t node_id)
{
    for (auto &s : s_state) {
        if (s.node_id == node_id) {
            return &s;
        }
    }
    for (auto &s : s_state) {
        if (s.node_id == 0) {
            memset(&s, 0, sizeof(s));
            s.node_id = node_id;
            return &s;
        }
    }
    return nullptr;
}

void fmt_num(char *out, size_t len, double v, int decimals)
{
    snprintf(out, len, "%.*f", decimals, v);
    for (char *p = out; *p; p++) {
        if (*p == '.') *p = ',';
    }
}

void now_str(char *out, size_t len)
{
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(out, len, "%d.%m. %H:%M", &tm);
}

/* ------------------------------------------------- Aktion bei Alarm */

void url_encode(const char *in, char *out, size_t len)
{
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(in); *p && o + 4 < len; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out[o++] = *p;
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = 0;
}

void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '%' && isxdigit(static_cast<unsigned char>(p[1])) && isxdigit(static_cast<unsigned char>(p[2]))) {
            char h[3] = {p[1], p[2], 0};
            *o++ = static_cast<char>(strtol(h, nullptr, 16));
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

/* Ersetzt {name} und {what} (URL-kodiert). */
void expand(const char *tpl, const char *name, const char *what, const char *value, char *out, size_t len)
{
    char en[96], ew[96], ev[96];
    url_encode(name, en, sizeof(en));
    url_encode(what, ew, sizeof(ew));
    url_encode(value, ev, sizeof(ev));
    size_t o = 0;
    for (const char *p = tpl; *p && o + 1 < len;) {
        const char *rep = nullptr;
        if (strncmp(p, "{name}", 6) == 0) {
            rep = en;
            p += 6;
        } else if (strncmp(p, "{what}", 6) == 0) {
            rep = ew;
            p += 6;
        } else if (strncmp(p, "{value}", 7) == 0) {
            rep = ev;
            p += 7;
        }
        if (rep) {
            for (; *rep && o + 1 < len; rep++) out[o++] = *rep;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = 0;
}

/*
 * HTTP GET. "http://benutzer:passwort@host/…" wird als Basic-Auth-Kopfzeile gesendet
 * (die Basic-Auth des ESP-HTTP-Clients ist in ESP-IDF standardmäßig abgeschaltet),
 * "xyz.local" wird per mDNS aufgelöst. Rückgabe: HTTP-Status oder -1.
 */
int http_get(const char *url_in, char *err, size_t err_len)
{
    const char *scheme_end = strstr(url_in, "://");
    if (!scheme_end || (strncmp(url_in, "http", 4) != 0)) {
        snprintf(err, err_len, "Adresse muss mit http:// beginnen");
        return -1;
    }
    const bool https = strncmp(url_in, "https://", 8) == 0;
    const char *auth = scheme_end + 3;
    const size_t auth_len = strcspn(auth, "/?#");
    const char *rest = auth + auth_len;

    // Benutzerdaten abtrennen
    char userinfo[128] = "";
    const char *hostport = auth;
    size_t hostport_len = auth_len;
    for (size_t i = auth_len; i > 0; i--) {
        if (auth[i - 1] == '@') {
            const size_t ul = i - 1 < sizeof(userinfo) - 1 ? i - 1 : sizeof(userinfo) - 1;
            memcpy(userinfo, auth, ul);
            userinfo[ul] = 0;
            hostport = auth + i;
            hostport_len = auth_len - i;
            break;
        }
    }
    char host[64], port[8] = "";
    {
        const char *colon = static_cast<const char *>(memchr(hostport, ':', hostport_len));
        const size_t hl = colon ? static_cast<size_t>(colon - hostport) : hostport_len;
        if (hl == 0 || hl >= sizeof(host)) {
            snprintf(err, err_len, "Ungültige Adresse");
            return -1;
        }
        memcpy(host, hostport, hl);
        host[hl] = 0;
        if (colon) {
            const size_t pl = hostport_len - hl - 1;
            if (pl < sizeof(port)) {
                memcpy(port, colon + 1, pl);
                port[pl] = 0;
            }
        }
    }
    // .local per mDNS auflösen
    const size_t hl = strlen(host);
    if (hl > 6 && strcasecmp(host + hl - 6, ".local") == 0) {
        char name[64];
        strlcpy(name, host, hl - 6 + 1);
        esp_ip4_addr_t addr = {};
        if (mdns_query_a(name, 3000, &addr) != ESP_OK) {
            snprintf(err, err_len, "%s nicht gefunden – bitte die IP-Adresse eintragen", host);
            return -1;
        }
        snprintf(host, sizeof(host), IPSTR, IP2STR(&addr));
    }
    char url[512];
    snprintf(url, sizeof(url), "%s://%s%s%s%s", https ? "https" : "http", host, port[0] ? ":" : "", port, rest[0] ? rest : "/");

    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 6000;
    cfg.method = HTTP_METHOD_GET;
    cfg.disable_auto_redirect = false;
    if (https) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        snprintf(err, err_len, "Ungültige Adresse");
        return -1;
    }
    if (userinfo[0]) {
        url_decode(userinfo);
        char b64[200] = "Basic ";
        size_t olen = 0;
        mbedtls_base64_encode(reinterpret_cast<unsigned char *>(b64 + 6), sizeof(b64) - 7, &olen,
                              reinterpret_cast<const unsigned char *>(userinfo), strlen(userinfo));
        b64[6 + olen] = 0;
        esp_http_client_set_header(h, "Authorization", b64);
    }
    esp_err_t e = esp_http_client_perform(h);
    int status = e == ESP_OK ? esp_http_client_get_status_code(h) : -1;
    if (e != ESP_OK) {
        snprintf(err, err_len, "%s nicht erreichbar (%s)", host, esp_err_to_name(e));
    } else if (status >= 300) {
        snprintf(err, err_len, "Antwort %d%s", status,
                 status == 401 ? " – Benutzer/Passwort falsch (http://admin:PASSWORT@…)" : "");
    }
    esp_http_client_cleanup(h);
    return status;
}

/* Alle URLs (eine pro Zeile) aufrufen. */
bool run_hooks(const char *list, const char *name, const char *what, const char *label, const char *value,
               uint32_t &done_mask)
{
    uint32_t bit = 1;
    char line[512], url[512], err[160];
    int ok = 0, fail = 0;
    err[0] = 0;
    const char *p = list;
    while (*p) {
        size_t n = strcspn(p, "\r\n");
        if (n > 0 && n < sizeof(line)) {
            memcpy(line, p, n);
            line[n] = 0;
            char *start = line;
            while (*start == ' ' || *start == '\t') start++;
            char *end = start + strlen(start);
            while (end > start && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
            if (*start && (done_mask & bit)) {
                ok++; // schon beim vorigen Versuch erfolgreich
                bit <<= 1;
            } else if (*start) {
                const uint32_t this_bit = bit;
                bit <<= 1;
                expand(start, name, what, value, url, sizeof(url));
                char e[160] = "";
                const int st = http_get(url, e, sizeof(e));
                if (st >= 200 && st < 300) {
                    ok++;
                    done_mask |= this_bit;
                } else {
                    fail++;
                    strlcpy(err, e, sizeof(err));
                }
            }
        }
        p += n;
        while (*p == '\r' || *p == '\n') p++;
    }
    char when[32];
    now_str(when, sizeof(when));
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (ok + fail == 0) {
        if (strncmp(label, "Test", 4) == 0) {
            snprintf(s_hook_status, sizeof(s_hook_status), "%s – %s: keine Adresse eingetragen", when, label);
        }
    } else if (fail == 0) {
        snprintf(s_hook_status, sizeof(s_hook_status), "%s – %s (%s): %d Adresse(n) OK", when, label, name, ok);
    } else {
        snprintf(s_hook_status, sizeof(s_hook_status), "%s – %s: FEHLER %s", when, label, err);
    }
    xSemaphoreGive(s_mtx);
    if (ok + fail) {
        ESP_LOGI(TAG, "%s (%s/%s): %d OK, %d Fehler %s", label, name, what, ok, fail, err);
    }
    return fail == 0;
}

/* Merkt über Neustarts hinweg, ob das Alarmwort auf der Wordclock gerade leuchtet. */
bool word_lit()
{
    uint8_t v = 0;
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "wc_lit", &v);
        nvs_close(h);
    }
    return v != 0;
}

void set_word_lit(bool on)
{
    if (word_lit() == on) return;
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "wc_lit", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ------------------------------------------------------- Wordclock */

/* {name}/{what} ersetzen (ohne Kodierung) */
void fill(const char *tpl, const char *name, const char *what, const char *value, char *out, size_t len)
{
    size_t o = 0;
    for (const char *p = tpl; *p && o + 1 < len;) {
        const char *rep = nullptr;
        if (strncmp(p, "{name}", 6) == 0) {
            rep = name;
            p += 6;
        } else if (strncmp(p, "{what}", 6) == 0) {
            rep = what;
            p += 6;
        } else if (strncmp(p, "{value}", 7) == 0) {
            rep = value;
            p += 7;
        }
        if (rep) {
            for (; *rep && o + 1 < len; rep++) out[o++] = *rep;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = 0;
}

bool wc_call(const cfg_t &c, const char *path, char *err, size_t err_len)
{
    const char *host = c.wc_host;
    if (strncmp(host, "http://", 7) == 0) host += 7;
    char h[64];
    strlcpy(h, host, sizeof(h));
    size_t hl = strlen(h);
    while (hl && h[hl - 1] == '/') h[--hl] = 0;
    char url[600];
    if (c.wc_pass[0]) {
        char pe[200];
        url_encode(c.wc_pass, pe, sizeof(pe));
        snprintf(url, sizeof(url), "http://admin:%s@%s%s", pe, h, path);
    } else {
        snprintf(url, sizeof(url), "http://%s%s", h, path);
    }
    const int st = http_get(url, err, err_len);
    return st >= 200 && st < 300;
}

void wc_status(const char *label, const char *name, bool ok, const char *err)
{
    char when[32];
    now_str(when, sizeof(when));
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (ok) {
        snprintf(s_wc_status, sizeof(s_wc_status), "%s – %s %s: OK", when, label, name);
    } else {
        snprintf(s_wc_status, sizeof(s_wc_status), "%s – %s %s: FEHLER %s", when, label, name, err);
    }
    xSemaphoreGive(s_mtx);
    ESP_LOGI(TAG, "Wordclock %s %s: %s %s", label, name, ok ? "OK" : "FEHLER", err);
}

void wc_scroll(const cfg_t &c, const char *tpl, const char *name, const char *what, const char *value,
               const char *color, int passes, bool &ok, char *err, size_t err_len)
{
    if (!tpl[0] || strcmp(tpl, "-") == 0) return; // "-" = keine Laufschrift
    char text[128], enc[400], path[480];
    fill(tpl, name, what, value, text, sizeof(text));
    url_encode(text, enc, sizeof(enc));
    snprintf(path, sizeof(path), "/api/scroll?text=%s&color=%s&passes=%d", enc, color, passes > 0 ? passes : 1);
    if (!wc_call(c, path, err, err_len)) ok = false;
}

/* Alarm auf der Wordclock: Wort einschalten (word) + Laufschrift des Sensors */
bool wc_alarm(const cfg_t &c, uint64_t id, int rule, const char *name, const char *what, const char *value, bool word,
              const char *label)
{
    if (!c.wc_on || !c.wc_host[0]) return true;
    bool ok = true;
    char err[160] = "";
    if (word && c.wc_word && c.wc_wordname[0]) {
        char wn[80], path[160];
        url_encode(c.wc_wordname, wn, sizeof(wn));
        snprintf(path, sizeof(path), "/api/extra?n=%s&on=1&color=%s", wn, c.wc_col_on);
        set_word_lit(true); // vorsichtshalber schon vor dem Aufruf
        if (!wc_call(c, path, err, sizeof(err))) ok = false;
    }
    const wc_txt_t *t = wc_txt_for(c, id);
    wc_scroll(c, t && t->on[0] ? t->on : c.wc_rule_on[rule], name, what, value, c.wc_col_on, c.wc_passes, ok, err,
              sizeof(err));
    wc_status(label, name, ok, err);
    return ok;
}

/* Entwarnung: laufende Alarm-Laufschrift abbrechen (samt Warteschlange), Entwarnung einmal zeigen,
   Wort aus (word_off), wenn kein Alarm mehr besteht */
bool wc_clear(const cfg_t &c, uint64_t id, int rule, const char *name, const char *what, const char *value,
              bool word_off, const char *label)
{
    if (!c.wc_on || !c.wc_host[0]) return true;
    bool ok = true;
    char err[160] = "";
    const bool known = rule >= 0 && rule < R_COUNT; // sonst: nur Wort ausschalten (Aufräumen nach Neustart)
    if (known && !wc_call(c, "/api/stop", err, sizeof(err))) ok = false;
    const wc_txt_t *t = wc_txt_for(c, id);
    if (known) wc_scroll(c, t && t->off[0] ? t->off : c.wc_rule_off[rule], name, what, value, c.wc_col_off, 1, ok, err,
              sizeof(err));
    if (word_off && c.wc_word && c.wc_wordname[0]) {
        char wn[80], path[160];
        url_encode(c.wc_wordname, wn, sizeof(wn));
        snprintf(path, sizeof(path), "/api/extra?n=%s&on=0", wn);
        if (wc_call(c, path, err, sizeof(err))) {
            set_word_lit(false);
        } else {
            ok = false;
        }
    }
    wc_status(label, name, ok, err);
    return ok;
}

/* ------------------------------------------------------ Auswertung */

struct evt_t {
    bool set;
    uint64_t id;
    int rule;
    char name[TF_NAME_LEN];
    char what[24];
    char value[24];
};

void set_evt(evt_t &e, uint64_t id, const char *name, int rule, const char *value = "")
{
    e.set = true;
    e.id = id;
    e.rule = rule;
    strlcpy(e.value, value, sizeof(e.value));
    strlcpy(e.name, name, sizeof(e.name));
    strlcpy(e.what, kRuleShort[rule], sizeof(e.what));
}

struct evts_t {
    evt_t e[TF_MAX_NODES];
    int n;
};

void add_evt(evts_t &l, uint64_t id, const char *name, int rule, const char *value = "")
{
    if (l.n < TF_MAX_NODES) set_evt(l.e[l.n++], id, name, rule, value);
}

/* Für die Anzeige „Aktive Alarme“ */
struct active_t {
    uint64_t id;
    char name[TF_NAME_LEN];
    uint8_t rule;
    bool mail, act;
    time_t started;
};
active_t s_active[TF_MAX_NODES * 2];
int s_active_n = 0;

bool rule_applies(int r, uint8_t type, bool outdoor)
{
    switch (r) {
    case R_HUM_HIGH:
    case R_HUM_LOW:
    case R_TEMP_HIGH:
    case R_TEMP_LOW:
        return type == TF_TYPE_CLIMATE && !outdoor; // draußen sind hohe Feuchte und Kälte normal
    case R_LEAK:
        return type == TF_TYPE_LEAK;
    case R_DOOR:
        return type == TF_TYPE_CONTACT;
    default:
        return true;
    }
}

void evaluate(const cfg_t &c)
{
    tf_snapshot_t snap[TF_MAX_NODES];
    const int count = sensors_snapshot(snap, TF_MAX_NODES);
    const int64_t now = esp_timer_get_time() / 1000000;
    char url[48];
    bridge_url(url, sizeof(url));
    static evts_t ons, offs;
    memset(&ons, 0, sizeof(ons));
    memset(&offs, 0, sizeof(offs));

    // Zustände entfernter Sensoren freigeben (laufende Aktion beenden)
    for (auto &st : s_state) {
        if (!st.node_id) continue;
        bool found = false;
        for (int i = 0; i < count; i++) {
            found |= snap[i].node_id == st.node_id;
        }
        if (!found) {
            for (int r = 0; r < R_COUNT; r++) {
                if (st.r[r].act) add_evt(offs, st.node_id, st.name, r);
            }
            st.node_id = 0;
        }
    }

    for (int i = 0; i < count; i++) {
        const tf_snapshot_t &s = snap[i];
        nstate_t *ns = state_for(s.node_id);
        if (!ns) {
            continue;
        }
        strlcpy(ns->name, s.name, sizeof(ns->name));
        const bool sensor_mail = c.enabled && !in_list(c.nomail, c.nomail_n, s.node_id);
        const bool sensor_act = !in_list(c.noact, c.noact_n, s.node_id);

        for (int r = 0; r < R_COUNT; r++) {
            rstate_t &st = ns->r[r];
            const bool applies = rule_applies(r, s.type, s.outdoor);
            const bool want_mail = applies && c.mail[r] && sensor_mail;
            const bool want_act = applies && c.act[r] && sensor_act;
            if (st.act && !want_act) { // Aktion für diese Regel/diesen Sensor abgewählt
                st.act = false;
                add_evt(offs, s.node_id, s.name, r);
            }
            if (!want_mail && !want_act) {
                memset(&st, 0, sizeof(st));
                continue;
            }

            bool cond = false, clear = false;
            int64_t delay = 0;
            char val[16] = "", lim[16] = "";
            const char *unit = "";
            const char *hint = "";
            switch (r) {
            case R_HUM_HIGH:
                cond = s.hum_valid && s.hum > c.hum_high;
                clear = s.hum_valid && s.hum < c.hum_high - 3;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.hum, 0);
                fmt_num(lim, sizeof(lim), c.hum_high, 0);
                unit = " %";
                hint = "Tipp: Stoßlüften (5–10 Minuten Fenster ganz auf) und Möbel etwas von Außenwänden abrücken, "
                       "um Schimmel vorzubeugen.";
                break;
            case R_HUM_LOW:
                cond = s.hum_valid && s.hum < c.hum_low;
                clear = s.hum_valid && s.hum > c.hum_low + 3;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.hum, 0);
                fmt_num(lim, sizeof(lim), c.hum_low, 0);
                unit = " %";
                break;
            case R_TEMP_HIGH:
                cond = s.temp_valid && s.temp > c.temp_high;
                clear = s.temp_valid && s.temp < c.temp_high - 1;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.temp, 1);
                fmt_num(lim, sizeof(lim), c.temp_high, 1);
                unit = " °C";
                break;
            case R_TEMP_LOW:
                cond = s.temp_valid && s.temp < c.temp_low;
                clear = s.temp_valid && s.temp > c.temp_low + 1;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.temp, 1);
                fmt_num(lim, sizeof(lim), c.temp_low, 1);
                unit = " °C";
                break;
            case R_BATT:
                cond = s.batt_valid && s.battery <= c.batt_low;
                clear = s.batt_valid && s.battery > c.batt_low + 5;
                fmt_num(val, sizeof(val), s.battery, 0);
                fmt_num(lim, sizeof(lim), c.batt_low, 0);
                unit = " %";
                hint = "Bitte neue Batterien einlegen.";
                break;
            case R_OFFLINE:
                // offline_s zählt auch, wenn der Sensor sich seit dem Start der Bridge nie gemeldet hat
                cond = s.offline_s > static_cast<int64_t>(c.offline_h * 3600);
                clear = s.offline_s == 0;
                fmt_num(val, sizeof(val), s.offline_s / 3600.0, 1);
                fmt_num(lim, sizeof(lim), c.offline_h, 1);
                unit = " h";
                hint = "Batterie und Abstand zur Bridge prüfen.";
                break;
            case R_LEAK:
                cond = s.bool_valid && s.bool_state;
                clear = s.bool_valid && !s.bool_state;
                strlcpy(val, "Wasser erkannt", sizeof(val));
                strlcpy(lim, "trocken", sizeof(lim));
                hint = "Bitte sofort nachsehen und Wasserzufuhr ggf. abstellen.";
                break;
            case R_DOOR:
                cond = s.bool_valid && !s.bool_state;
                clear = s.bool_valid && s.bool_state;
                delay = c.door_min * 60;
                fmt_num(val, sizeof(val), s.bool_age_s / 60.0, 0);
                fmt_num(lim, sizeof(lim), c.door_min, 0);
                unit = " min";
                hint = "Heizung läuft eventuell umsonst – bitte schließen.";
                break;
            }
            char vu[24] = "";
            if (r != R_LEAK) {
                snprintf(vu, sizeof(vu), "%s%s", val, unit);
            }
            const char *what = kRuleLong[r];
            const char *val_label = r == R_OFFLINE ? "Keine Verbindung seit" : r == R_DOOR ? "Offen seit" : "Aktueller Wert";
            mail_t m;
            bool send = false;

            if (!st.active) {
                if (cond) {
                    if (st.since_s == 0) {
                        st.since_s = now;
                    }
                    if (now - st.since_s >= delay) {
                        st.active = true;
                        st.started = time(nullptr);
                        st.last_sent_s = now;
                        if (want_mail) {
                            send = true;
                            snprintf(m.subject, sizeof(m.subject), "%s: %s (%s%s)", s.name, what, val, unit);
                            snprintf(m.body, sizeof(m.body),
                                     "%s – %s\n\n%s: %s%s\nGrenzwert: %s%s\n\n%s\n\nAlle Werte: %s\n\n-- \n"
                                     "TIMMERFLOTTE-Bridge",
                                     s.name, what, val_label, val, unit, lim, unit, hint, url);
                        }
                        if (want_act) {
                            st.act = true;
                            add_evt(ons, s.node_id, s.name, r, vu);
                        }
                    }
                } else {
                    st.since_s = 0;
                }
            } else if (clear) {
                st.active = false;
                st.since_s = 0;
                if (want_mail && c.clear_mail) {
                    send = true;
                    snprintf(m.subject, sizeof(m.subject), "Entwarnung %s: %s vorbei", s.name, what);
                    snprintf(m.body, sizeof(m.body),
                             "%s – %s ist vorbei.\n\nAktueller Wert: %s%s\n\nAlle Werte: %s\n\n-- \n"
                             "TIMMERFLOTTE-Bridge",
                             s.name, what, r == R_LEAK ? "trocken" : r == R_DOOR ? "geschlossen" : val,
                             r == R_LEAK || r == R_DOOR ? "" : unit, url);
                }
                if (st.act) {
                    st.act = false;
                    add_evt(offs, s.node_id, s.name, r, vu);
                }
            } else {
                if (want_mail && c.repeat_h > 0 && now - st.last_sent_s >= static_cast<int64_t>(c.repeat_h * 3600)) {
                    st.last_sent_s = now;
                    send = true;
                    snprintf(m.subject, sizeof(m.subject), "Erinnerung %s: %s (%s%s)", s.name, what, val, unit);
                    snprintf(m.body, sizeof(m.body),
                             "%s – %s besteht weiterhin.\n\n%s: %s%s\nGrenzwert: %s%s\n\n%s\n\nAlle Werte: %s\n\n"
                             "-- \nTIMMERFLOTTE-Bridge",
                             s.name, what, val_label, val, unit, lim, unit, hint, url);
                }
                if (want_act && !st.act) { // Aktion erst nachträglich angehakt
                    st.act = true;
                    add_evt(ons, s.node_id, s.name, r, vu);
                }
            }
            if (send) {
                queue_mail(m, s.node_id, static_cast<uint8_t>(r));
            }
        }
    }

    // Übersicht der aktiven Alarme und erster Alarm mit Aktion
    int n_act = 0;
    evt_t first_act = {};
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_active_n = 0;
    for (auto &ns : s_state) {
        if (!ns.node_id) continue;
        for (int r = 0; r < R_COUNT; r++) {
            const rstate_t &st = ns.r[r];
            if (!st.active) continue;
            if (st.act) {
                if (!n_act) set_evt(first_act, ns.node_id, ns.name, r);
                n_act++;
            }
            if (s_active_n < static_cast<int>(sizeof(s_active) / sizeof(s_active[0]))) {
                active_t &a = s_active[s_active_n++];
                strlcpy(a.name, ns.name, sizeof(a.name));
                a.rule = r;
                a.act = st.act;
                a.started = st.started;
                a.mail = c.enabled && c.mail[r] && !in_list(c.nomail, c.nomail_n, ns.node_id);
                a.id = ns.node_id;
            }
        }
    }
    s_n_act = n_act;
    // Überholtes streichen: Alarm ist vorbei -> offene „an“-Aufträge weg; neuer Alarm -> offene „aus“-Aufträge weg
    for (int i = 0; i < offs.n; i++) {
        s_queue.cancel(JOB_WC_ON, offs.e[i].id, offs.e[i].rule);
        s_queue.cancel(JOB_HOOK_ON, offs.e[i].id, offs.e[i].rule);
    }
    for (int i = 0; i < ons.n; i++) {
        s_queue.cancel(JOB_WC_OFF, ons.e[i].id, ons.e[i].rule);
        s_queue.cancel_kind(JOB_HOOK_OFF);
    }
    if (!c.enabled) s_queue.cancel_kind(JOB_MAIL);
    if (!c.wc_on) {
        s_queue.cancel_kind(JOB_WC_ON);
        s_queue.cancel_kind(JOB_WC_OFF);
    }
    xSemaphoreGive(s_mtx);
    const bool use_wc = c.wc_on && c.wc_host[0];

    // Entwarnungen: Text je Sensor; das Wort geht aus, sobald kein Alarm mit Aktion mehr besteht
    for (int i = 0; i < offs.n && use_wc; i++) {
        const evt_t &e = offs.e[i];
        queue_action(JOB_WC_OFF, e.id, e.rule, e.name, e.what, e.value);
    }
    if (offs.n && n_act == 0 && c.hook_off[0]) {
        const evt_t &e = offs.e[offs.n - 1];
        queue_action(JOB_HOOK_OFF, e.id, e.rule, e.name, e.what, e.value);
    }
    // Neue Alarme
    for (int i = 0; i < ons.n; i++) {
        const evt_t &e = ons.e[i];
        if (use_wc) queue_action(JOB_WC_ON, e.id, e.rule, e.name, e.what, e.value);
        if (c.hook_on[0]) queue_action(JOB_HOOK_ON, e.id, e.rule, e.name, e.what, e.value);
    }
    if (ons.n) {
        s_hook_last_s = now;
    } else if (n_act > 0 && c.hook_repeat_min > 0 && now - s_hook_last_s >= c.hook_repeat_min * 60) {
        const evt_t &e = first_act;
        s_hook_last_s = now;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        const bool open = s_queue.pending(e.id, e.rule, false);
        xSemaphoreGive(s_mtx);
        if (!open) {
            if (use_wc) queue_action(JOB_WC_ON, e.id, e.rule, e.name, e.what, e.value);
            if (c.hook_on[0]) queue_action(JOB_HOOK_ON, e.id, e.rule, e.name, e.what, e.value);
        }
    }

    // Nach einem Neustart: leuchtet das Alarmwort noch, obwohl der Alarm inzwischen vorbei ist?
    static bool s_word_checked = false;
    if (!s_word_checked && now >= 600) {
        bool unknown = false; // ein Wassermelder hat sich noch nicht gemeldet -> Wort lieber stehen lassen
        for (int i = 0; i < count; i++) {
            unknown |= snap[i].type == TF_TYPE_LEAK && !snap[i].bool_valid &&
                       !in_list(c.noact, c.noact_n, snap[i].node_id);
        }
        if (n_act > 0) {
            s_word_checked = true;
        } else if (!unknown) {
            s_word_checked = true;
            if (use_wc && word_lit()) queue_action(JOB_WC_OFF, 0, 0xFF, "", "", "");
        }
    }
}

/* Führt einen Auftrag aus. */
bool run_job(const cfg_t &c, job_t &j)
{
    switch (j.kind) {
    case JOB_MAIL:
        return send_mail_now(c, j.mail, j.test);
    case JOB_WC_ON:
        return wc_alarm(c, j.id, j.rule, j.name, j.what, j.value, true, j.test ? "Test Alarm" : "Alarm");
    case JOB_WC_OFF: {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        const bool word_off = s_n_act == 0;
        xSemaphoreGive(s_mtx);
        return wc_clear(c, j.id, j.rule, j.name, j.what, j.value, word_off, j.test ? "Test Entwarnung" : "Entwarnung");
    }
    case JOB_HOOK_ON:
        return run_hooks(c.hook_on, j.name, j.what, j.test ? "Test Alarm" : "Alarm", j.value, j.done_mask);
    case JOB_HOOK_OFF:
        return run_hooks(c.hook_off, j.name, j.what, j.test ? "Test Entwarnung" : "Entwarnung", j.value, j.done_mask);
    }
    return true;
}

cfg_t *alloc_cfg()
{
    cfg_t *p = static_cast<cfg_t *>(heap_caps_malloc(sizeof(cfg_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!p) p = static_cast<cfg_t *>(malloc(sizeof(cfg_t)));
    configASSERT(p);
    return p;
}

/* Eigener Task: langsame Server halten die Alarmprüfung nicht mehr auf. */
void sender_task(void *)
{
    cfg_t &c = *alloc_cfg();
    job_t *j = static_cast<job_t *>(heap_caps_malloc(sizeof(job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!j) j = static_cast<job_t *>(malloc(sizeof(job_t)));
    configASSERT(j);
    while (true) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        const int64_t now = mono_s();
        job_t *d = s_queue.due(now);
        const int64_t wait = s_queue.wait_s(now);
        if (d) {
            *j = *d;
            c = *s_cfg;
        }
        xSemaphoreGive(s_mtx);
        if (!d) {
            ulTaskNotifyTake(pdTRUE, wait < 0 ? portMAX_DELAY : pdMS_TO_TICKS(1000 * (wait < 600 ? wait + 1 : 600)));
            continue;
        }
        const bool ok = run_job(c, *j);
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        const bool gave_up = s_queue.finish(j->seq, ok, j->done_mask, mono_s());
        xSemaphoreGive(s_mtx);
        if (gave_up) ESP_LOGE(TAG, "Zustellung nach 24 h aufgegeben (%s)", j->kind == JOB_MAIL ? j->mail.subject : j->name);
    }
}

uint64_t s_test_node = 0;
int s_test_mode = 0; // 0 = Wordclock + Adressen, 1 = nur Wordclock, 2 = nur Adressen

/* Testwerte: gewählter Sensor, sonst erster Wassersensor, sonst "Test" */
uint64_t test_names(uint64_t node, char *name, size_t nlen, char *what, size_t wlen, int &rule, char *value,
                    size_t vlen)
{
    rule = R_LEAK;
    value[0] = 0;
    tf_snapshot_t snap[TF_MAX_NODES];
    const int count = sensors_snapshot(snap, TF_MAX_NODES);
    strlcpy(name, "Test", nlen);
    strlcpy(what, kRuleShort[R_LEAK], wlen);
    const tf_snapshot_t *pick = nullptr;
    for (int i = 0; i < count; i++) {
        if (node ? snap[i].node_id == node : snap[i].type == TF_TYPE_LEAK) {
            pick = &snap[i];
            break;
        }
    }
    if (!pick) return 0;
    strlcpy(name, pick->name, nlen);
    const int r = pick->type == TF_TYPE_LEAK ? R_LEAK : pick->type == TF_TYPE_CONTACT ? R_DOOR : R_HUM_HIGH;
    strlcpy(what, kRuleShort[r], wlen);
    rule = r;
    if (r == R_HUM_HIGH && pick->hum_valid) {
        char v[16];
        fmt_num(v, sizeof(v), pick->hum, 0);
        snprintf(value, vlen, "%s %%", v);
    } else if (r == R_DOOR) {
        strlcpy(value, "5 min", vlen);
    }
    return pick->node_id;
}

enum : uint32_t { N_TESTMAIL = 1, N_HOOK_ON = 2, N_HOOK_OFF = 4, N_KICK = 8 };

void alerts_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(30000)); // Sensoren nach dem Start erst einmal melden lassen
    cfg_t &c = *alloc_cfg();
    while (true) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(60000));
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        c = *s_cfg;
        xSemaphoreGive(s_mtx);
        if (bits & N_TESTMAIL) {
            char url[48];
            bridge_url(url, sizeof(url));
            mail_t m;
            snprintf(m.subject, sizeof(m.subject), "Testmail der TIMMERFLOTTE-Bridge");
            snprintf(m.body, sizeof(m.body),
                     "Hallo!\n\nDiese Testmail zeigt, dass die E-Mail-Benachrichtigungen funktionieren.\n\n"
                     "Weboberfläche: %s\n\n-- \nTIMMERFLOTTE-Bridge",
                     url);
            queue_mail(m, 0, 0xFF, true);
        }
        if (bits & (N_HOOK_ON | N_HOOK_OFF)) {
            char name[TF_NAME_LEN], what[24], value[24];
            int rule = R_LEAK;
            const uint64_t id = test_names(s_test_node, name, sizeof(name), what, sizeof(what), rule, value, sizeof(value));
            const bool t_wc = s_test_mode != 2, t_url = s_test_mode != 1;
            if (bits & N_HOOK_ON) {
                if (!t_wc) {
                } else if (c.wc_on) {
                    queue_action(JOB_WC_ON, id, rule, name, what, value, true);
                } else {
                    xSemaphoreTake(s_mtx, portMAX_DELAY);
                    strlcpy(s_wc_status, "Wordclock ist ausgeschaltet.", sizeof(s_wc_status));
                    xSemaphoreGive(s_mtx);
                }
                if (t_url) queue_action(JOB_HOOK_ON, id, rule, name, what, value, true);
            }
            if (bits & N_HOOK_OFF) {
                if (t_wc && c.wc_on) queue_action(JOB_WC_OFF, id, rule, name, what, value, true);
                if (t_url) queue_action(JOB_HOOK_OFF, id, rule, name, what, value, true);
            }
        }
        evaluate(c);
        app_publish_name(); // http://timmerflotte.local aktuell halten
    }
}

} // namespace

void alerts_init()
{
    s_mtx = xSemaphoreCreateMutex();
    s_cfg = static_cast<cfg_t *>(heap_caps_calloc(1, sizeof(cfg_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_cfg) {
        s_cfg = static_cast<cfg_t *>(calloc(1, sizeof(cfg_t)));
    }
    load_cfg();
    memset(s_state, 0, sizeof(s_state));
    s_queue.cap = 32;
    s_queue.jobs = static_cast<job_t *>(heap_caps_calloc(s_queue.cap, sizeof(job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_queue.jobs) {
        s_queue.cap = 6;
        s_queue.jobs = static_cast<job_t *>(calloc(s_queue.cap, sizeof(job_t)));
        configASSERT(s_queue.jobs);
    }
    xTaskCreate(alerts_task, "tf_alerts", 8192, nullptr, 3, &s_task);
    xTaskCreate(sender_task, "tf_send", 10240, nullptr, 3, &s_send_task);
}

char *alerts_config_json()
{
    tf_snapshot_t snap[TF_MAX_NODES];
    const int count = sensors_snapshot(snap, TF_MAX_NODES);
    static const char *const kType[] = {"climate", "contact", "leak"};

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cJSON *o = cfg_to_json(*s_cfg, false);
    cJSON_AddStringToObject(o, "status", s_status);
    cJSON_AddStringToObject(o, "hook_status", s_hook_status);
    cJSON_AddStringToObject(o, "wc_status", s_wc_status);
    cJSON_AddNumberToObject(o, "queued", s_queue.count());
    cJSON *act = cJSON_AddArrayToObject(o, "active");
    for (int i = 0; i < s_active_n; i++) {
        const active_t &a = s_active[i];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", a.name);
        cJSON_AddStringToObject(e, "rule", kRuleKey[a.rule]);
        cJSON_AddStringToObject(e, "what", kRuleLong[a.rule]);
        cJSON_AddNumberToObject(e, "since", static_cast<double>(a.started));
        const auto how = [&](bool on, bool mail) {
            return !on ? "off" : s_queue.pending(a.id, a.rule, mail) ? "pending" : "sent";
        };
        cJSON_AddStringToObject(e, "mail", how(a.mail, true));
        cJSON_AddStringToObject(e, "act", how(a.act, false));
        cJSON_AddItemToArray(act, e);
    }
    xSemaphoreGive(s_mtx);

    cJSON *sens = cJSON_AddArrayToObject(o, "sensors");
    for (int i = 0; i < count; i++) {
        cJSON *e = cJSON_CreateObject();
        char id[20];
        snprintf(id, sizeof(id), "%" PRIX64, snap[i].node_id);
        cJSON_AddStringToObject(e, "id", id);
        cJSON_AddStringToObject(e, "name", snap[i].name);
        cJSON_AddStringToObject(e, "type", snap[i].type < 3 ? kType[snap[i].type] : "climate");
        cJSON_AddItemToArray(sens, e);
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

esp_err_t alerts_save_json(const char *json, char *err, size_t err_len)
{
    cJSON *o = cJSON_Parse(json);
    if (!o) {
        snprintf(err, err_len, "Ungültige Anfrage");
        return ESP_ERR_INVALID_ARG;
    }
    cfg_t *cp = static_cast<cfg_t *>(heap_caps_malloc(sizeof(cfg_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!cp) cp = static_cast<cfg_t *>(malloc(sizeof(cfg_t)));
    if (!cp) {
        cJSON_Delete(o);
        snprintf(err, err_len, "Kein Speicher");
        return ESP_ERR_NO_MEM;
    }
    cfg_t &c = *cp;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    c = *s_cfg;
    xSemaphoreGive(s_mtx);
    char old_pass[sizeof(c.pass)], old_wc_pass[sizeof(c.wc_pass)];
    strlcpy(old_pass, c.pass, sizeof(old_pass));
    strlcpy(old_wc_pass, c.wc_pass, sizeof(old_wc_pass));
    c.pass[0] = 0;
    c.wc_pass[0] = 0;
    cfg_from_json(o, c, true);
    bool wc_pass_clear = false;
    get_bool(o, "wc_pass_clear", wc_pass_clear);
    cJSON_Delete(o);
    if (!c.pass[0]) {
        strlcpy(c.pass, old_pass, sizeof(c.pass)); // leer = unverändert
    }
    if (!c.wc_pass[0] && !wc_pass_clear) {
        strlcpy(c.wc_pass, old_wc_pass, sizeof(c.wc_pass));
    }
    esp_err_t res = ESP_OK;
    if (c.port < 1 || c.port > 65535) {
        snprintf(err, err_len, "Ungültiger Port");
        res = ESP_ERR_INVALID_ARG;
    }
    if (c.delay_min < 0) c.delay_min = 0;
    if (c.door_min < 0) c.door_min = 0;
    if (c.hook_repeat_min < 0) c.hook_repeat_min = 0;
    if (c.wc_passes < 1) c.wc_passes = 1;
    if (c.wc_passes > 10) c.wc_passes = 10;
    if (res == ESP_OK && c.enabled && (!c.host[0] || !c.from[0] || !c.to[0])) {
        snprintf(err, err_len, "Für E-Mails bitte Server, Absender und Empfänger ausfüllen.");
        res = ESP_ERR_INVALID_ARG;
    }
    if (res == ESP_OK && c.wc_on && !c.wc_host[0]) {
        snprintf(err, err_len, "Für die Wordclock bitte die Adresse eintragen.");
        res = ESP_ERR_INVALID_ARG;
    }
    if (res == ESP_OK) {
        res = store_cfg(c);
        if (res != ESP_OK) {
            snprintf(err, err_len, "Speichern fehlgeschlagen");
        }
    }
    if (res == ESP_OK) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        *s_cfg = c;
        xSemaphoreGive(s_mtx);
        alerts_kick();
    }
    free(cp);
    return res;
}

void alerts_send_test()
{
    if (s_task) {
        xTaskNotify(s_task, N_TESTMAIL, eSetBits);
    }
}

void alerts_test_hook(bool on, uint64_t node_id, int mode)
{
    if (s_task) {
        s_test_node = node_id;
        s_test_mode = mode;
        xTaskNotify(s_task, on ? N_HOOK_ON : N_HOOK_OFF, eSetBits);
    }
}

void alerts_kick()
{
    if (s_task) {
        xTaskNotify(s_task, N_KICK, eSetBits);
    }
}
