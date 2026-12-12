/*
 * E-Mail-Benachrichtigungen
 *
 * Prüft jede Minute alle Sensoren gegen die eingestellten Grenzwerte und verschickt bei
 * Ereignissen eine Mail per SMTP über SSL/TLS (Port 465, z. B. GMX, web.de, Gmail mit
 * App-Passwort, T-Online, Strato, IONOS).
 *
 * Regeln (je Sensor):  Luftfeuchte hoch/niedrig, Temperatur hoch/niedrig  (mit Mindestdauer)
 *                      Batterie schwach, Sensor nicht erreichbar
 * Wiederholung solange der Zustand anhält (einstellbar), optional Entwarnung.
 */
#include "alerts.h"
#include "sensor_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cJSON.h>
#include <esp_crt_bundle.h>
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

namespace {

struct cfg_t {
    bool enabled;
    char host[64];
    int port;
    char user[96];
    char pass[96];
    char from[96];
    char to[192];
    bool hum_high_on;
    double hum_high;
    bool hum_low_on;
    double hum_low;
    bool temp_high_on;
    double temp_high;
    bool temp_low_on;
    double temp_low;
    int delay_min;
    bool batt_on;
    double batt_low;
    bool offline_on;
    double offline_h;
    double repeat_h;
    bool clear_mail;
    bool leak_on;      // KLIPPBOK: Wasser erkannt -> sofort
    bool door_on;      // MYGGBETT: länger offen als door_min
    int door_min;
};

enum rule_t { R_HUM_HIGH, R_HUM_LOW, R_TEMP_HIGH, R_TEMP_LOW, R_BATT, R_OFFLINE, R_LEAK, R_DOOR, R_COUNT };

struct rstate_t {
    int64_t since_s;
    bool active;
    int64_t last_sent_s;
};

struct nstate_t {
    uint64_t node_id;
    rstate_t r[R_COUNT];
};

struct mail_t {
    char subject[128];
    char body[700];
};

cfg_t s_cfg;
SemaphoreHandle_t s_mtx;
TaskHandle_t s_task;
nstate_t s_state[TF_MAX_NODES];
char s_status[192] = "Noch keine Mail versendet.";

void set_defaults(cfg_t &c)
{
    memset(&c, 0, sizeof(c));
    c.port = 465;
    c.hum_high_on = true;
    c.hum_high = 65;
    c.hum_low = 35;
    c.temp_high = 28;
    c.temp_low = 12;
    c.delay_min = 30;
    c.batt_on = true;
    c.batt_low = 15;
    c.offline_on = true;
    c.offline_h = 2;
    c.repeat_h = 12;
    c.clear_mail = true;
    c.leak_on = true;
    c.door_on = false;
    c.door_min = 10;
}

/* ------------------------------------------------------ JSON <-> cfg */

void get_str(cJSON *o, const char *k, char *dst, size_t len)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsString(i)) {
        strlcpy(dst, i->valuestring, len);
    }
}

void get_bool(cJSON *o, const char *k, bool &dst)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsBool(i)) {
        dst = cJSON_IsTrue(i);
    }
}

void get_num(cJSON *o, const char *k, double &dst)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(i)) {
        dst = i->valuedouble;
    }
}

void get_int(cJSON *o, const char *k, int &dst)
{
    cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(i)) {
        dst = i->valueint;
    }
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
    get_bool(o, "hum_high_on", c.hum_high_on);
    get_num(o, "hum_high", c.hum_high);
    get_bool(o, "hum_low_on", c.hum_low_on);
    get_num(o, "hum_low", c.hum_low);
    get_bool(o, "temp_high_on", c.temp_high_on);
    get_num(o, "temp_high", c.temp_high);
    get_bool(o, "temp_low_on", c.temp_low_on);
    get_num(o, "temp_low", c.temp_low);
    get_int(o, "delay_min", c.delay_min);
    get_bool(o, "batt_on", c.batt_on);
    get_num(o, "batt_low", c.batt_low);
    get_bool(o, "offline_on", c.offline_on);
    get_num(o, "offline_h", c.offline_h);
    get_num(o, "repeat_h", c.repeat_h);
    get_bool(o, "clear_mail", c.clear_mail);
    get_bool(o, "leak_on", c.leak_on);
    get_bool(o, "door_on", c.door_on);
    get_int(o, "door_min", c.door_min);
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
    cJSON_AddBoolToObject(o, "hum_high_on", c.hum_high_on);
    cJSON_AddNumberToObject(o, "hum_high", c.hum_high);
    cJSON_AddBoolToObject(o, "hum_low_on", c.hum_low_on);
    cJSON_AddNumberToObject(o, "hum_low", c.hum_low);
    cJSON_AddBoolToObject(o, "temp_high_on", c.temp_high_on);
    cJSON_AddNumberToObject(o, "temp_high", c.temp_high);
    cJSON_AddBoolToObject(o, "temp_low_on", c.temp_low_on);
    cJSON_AddNumberToObject(o, "temp_low", c.temp_low);
    cJSON_AddNumberToObject(o, "delay_min", c.delay_min);
    cJSON_AddBoolToObject(o, "batt_on", c.batt_on);
    cJSON_AddNumberToObject(o, "batt_low", c.batt_low);
    cJSON_AddBoolToObject(o, "offline_on", c.offline_on);
    cJSON_AddNumberToObject(o, "offline_h", c.offline_h);
    cJSON_AddNumberToObject(o, "repeat_h", c.repeat_h);
    cJSON_AddBoolToObject(o, "clear_mail", c.clear_mail);
    cJSON_AddBoolToObject(o, "leak_on", c.leak_on);
    cJSON_AddBoolToObject(o, "door_on", c.door_on);
    cJSON_AddNumberToObject(o, "door_min", c.door_min);
    return o;
}

void load_cfg()
{
    set_defaults(s_cfg);
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = 0;
    if (nvs_get_str(h, "alertcfg", nullptr, &len) == ESP_OK && len > 0) {
        char *buf = static_cast<char *>(malloc(len));
        if (buf && nvs_get_str(h, "alertcfg", buf, &len) == ESP_OK) {
            cJSON *o = cJSON_Parse(buf);
            if (o) {
                cfg_from_json(o, s_cfg, true);
                cJSON_Delete(o);
            }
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
        err = nvs_set_str(h, "alertcfg", s);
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
    char buf[512];
    size_t used = 0;
    while (true) {
        int r = esp_tls_conn_read(tls, buf + used, sizeof(buf) - 1 - used);
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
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

void send_and_log(const cfg_t &c, const mail_t &m)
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
        snprintf(s_status, sizeof(s_status), "%s – FEHLER: %s", when, err);
    }
    xSemaphoreGive(s_mtx);
    if (ok) {
        ESP_LOGI(TAG, "Mail gesendet: %s", m.subject);
    } else {
        ESP_LOGE(TAG, "Mail fehlgeschlagen: %s", err);
    }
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

void evaluate(const cfg_t &c)
{
    tf_snapshot_t snap[TF_MAX_NODES];
    const int count = sensors_snapshot(snap, TF_MAX_NODES);
    const int64_t now = esp_timer_get_time() / 1000000;
    char url[48];
    bridge_url(url, sizeof(url));

    // Zustände entfernter Sensoren freigeben
    for (auto &st : s_state) {
        bool found = false;
        for (int i = 0; i < count; i++) {
            found |= snap[i].node_id == st.node_id;
        }
        if (!found) {
            st.node_id = 0;
        }
    }

    for (int i = 0; i < count; i++) {
        const tf_snapshot_t &s = snap[i];
        nstate_t *ns = state_for(s.node_id);
        if (!ns) {
            continue;
        }
        for (int r = 0; r < R_COUNT; r++) {
            bool on = false, cond = false, clear = false;
            int64_t delay = 0;
            char val[16] = "", lim[16] = "";
            const char *what = "";
            const char *hint = "";
            switch (r) {
            case R_HUM_HIGH:
                on = c.hum_high_on;
                cond = s.hum_valid && s.hum > c.hum_high;
                clear = s.hum_valid && s.hum < c.hum_high - 3;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.hum, 0);
                fmt_num(lim, sizeof(lim), c.hum_high, 0);
                what = "Luftfeuchte hoch";
                hint = "Tipp: Stoßlüften (5–10 Minuten Fenster ganz auf) und Möbel etwas von Außenwänden abrücken, "
                       "um Schimmel vorzubeugen.";
                break;
            case R_HUM_LOW:
                on = c.hum_low_on;
                cond = s.hum_valid && s.hum < c.hum_low;
                clear = s.hum_valid && s.hum > c.hum_low + 3;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.hum, 0);
                fmt_num(lim, sizeof(lim), c.hum_low, 0);
                what = "Luftfeuchte niedrig";
                break;
            case R_TEMP_HIGH:
                on = c.temp_high_on;
                cond = s.temp_valid && s.temp > c.temp_high;
                clear = s.temp_valid && s.temp < c.temp_high - 1;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.temp, 1);
                fmt_num(lim, sizeof(lim), c.temp_high, 1);
                what = "Temperatur hoch";
                break;
            case R_TEMP_LOW:
                on = c.temp_low_on;
                cond = s.temp_valid && s.temp < c.temp_low;
                clear = s.temp_valid && s.temp > c.temp_low + 1;
                delay = c.delay_min * 60;
                fmt_num(val, sizeof(val), s.temp, 1);
                fmt_num(lim, sizeof(lim), c.temp_low, 1);
                what = "Temperatur niedrig";
                break;
            case R_BATT:
                on = c.batt_on;
                cond = s.batt_valid && s.battery <= c.batt_low;
                clear = s.batt_valid && s.battery > c.batt_low + 5;
                fmt_num(val, sizeof(val), s.battery, 0);
                fmt_num(lim, sizeof(lim), c.batt_low, 0);
                what = "Batterie schwach";
                hint = "Bitte 2 neue AAA-Batterien einlegen.";
                break;
            case R_LEAK:
                on = c.leak_on && s.type == TF_TYPE_LEAK;
                cond = s.bool_valid && s.bool_state;
                clear = s.bool_valid && !s.bool_state;
                strlcpy(val, "Wasser erkannt", sizeof(val));
                strlcpy(lim, "trocken", sizeof(lim));
                what = "WASSER ERKANNT";
                hint = "Bitte sofort nachsehen und Wasserzufuhr ggf. abstellen.";
                break;
            case R_DOOR:
                on = c.door_on && s.type == TF_TYPE_CONTACT;
                cond = s.bool_valid && !s.bool_state;
                clear = s.bool_valid && s.bool_state;
                delay = c.door_min * 60;
                fmt_num(val, sizeof(val), s.bool_age_s / 60.0, 0);
                fmt_num(lim, sizeof(lim), c.door_min, 0);
                what = "Tür/Fenster offen";
                hint = "Heizung läuft eventuell umsonst – bitte schließen.";
                break;
            case R_OFFLINE:
                on = c.offline_on;
                cond = s.age_s >= 0 && s.age_s > static_cast<int64_t>(c.offline_h * 3600);
                clear = s.age_s >= 0 && s.age_s < 600;
                fmt_num(val, sizeof(val), s.age_s / 3600.0, 1);
                fmt_num(lim, sizeof(lim), c.offline_h, 1);
                what = "Sensor meldet sich nicht";
                hint = "Batterie und Abstand zur Bridge prüfen.";
                break;
            }
            rstate_t &st = ns->r[r];
            if (!on) {
                memset(&st, 0, sizeof(st));
                continue;
            }
            const bool unit_pct = r == R_HUM_HIGH || r == R_HUM_LOW || r == R_BATT;
            const char *unit = unit_pct ? " %" : r == R_OFFLINE ? " h" : r == R_DOOR ? " min" : r == R_LEAK ? "" : " °C";
            mail_t m;
            bool send = false;
            if (!st.active) {
                if (cond) {
                    if (st.since_s == 0) {
                        st.since_s = now;
                    }
                    if (now - st.since_s >= delay) {
                        st.active = true;
                        st.last_sent_s = now;
                        send = true;
                        snprintf(m.subject, sizeof(m.subject), "%s: %s (%s%s)", s.name, what, val, unit);
                        snprintf(m.body, sizeof(m.body),
                                 "%s – %s\n\n%s: %s%s\nGrenzwert: %s%s\n\n%s\n\n"
                                 "Alle Werte: %s\n\n-- \nTIMMERFLOTTE-Bridge",
                                 s.name, what, r == R_OFFLINE ? "Letzte Meldung vor" : "Aktueller Wert", val, unit,
                                 lim, unit, hint, url);
                    }
                } else {
                    st.since_s = 0;
                }
            } else if (clear) {
                st.active = false;
                st.since_s = 0;
                if (c.clear_mail) {
                    send = true;
                    snprintf(m.subject, sizeof(m.subject), "Entwarnung %s: %s vorbei (%s%s)", s.name, what, val,
                             unit);
                    snprintf(m.body, sizeof(m.body),
                             "%s – %s ist wieder im normalen Bereich.\n\nAktueller Wert: %s%s\n\n"
                             "Alle Werte: %s\n\n-- \nTIMMERFLOTTE-Bridge",
                             s.name, what, val, unit, url);
                }
            } else if (c.repeat_h > 0 && now - st.last_sent_s >= static_cast<int64_t>(c.repeat_h * 3600)) {
                st.last_sent_s = now;
                send = true;
                snprintf(m.subject, sizeof(m.subject), "Erinnerung %s: %s (%s%s)", s.name, what, val, unit);
                snprintf(m.body, sizeof(m.body),
                         "%s – %s besteht weiterhin.\n\nAktueller Wert: %s%s\nGrenzwert: %s%s\n\n%s\n\n"
                         "Alle Werte: %s\n\n-- \nTIMMERFLOTTE-Bridge",
                         s.name, what, val, unit, lim, unit, hint, url);
            }
            if (send) {
                send_and_log(c, m);
            }
        }
    }
}

void alerts_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(60000)); // Sensoren nach dem Start erst einmal melden lassen
    while (true) {
        const bool test = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(60000)) > 0;
        cfg_t c;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        c = s_cfg;
        xSemaphoreGive(s_mtx);
        if (test) {
            char url[48];
            bridge_url(url, sizeof(url));
            mail_t m;
            snprintf(m.subject, sizeof(m.subject), "Testmail der TIMMERFLOTTE-Bridge");
            snprintf(m.body, sizeof(m.body),
                     "Hallo!\n\nDiese Testmail zeigt, dass die Benachrichtigungen funktionieren.\n\n"
                     "Weboberfläche: %s\n\n-- \nTIMMERFLOTTE-Bridge",
                     url);
            send_and_log(c, m);
            continue;
        }
        if (c.enabled) {
            evaluate(c);
        }
    }
}

} // namespace

void alerts_init()
{
    s_mtx = xSemaphoreCreateMutex();
    load_cfg();
    memset(s_state, 0, sizeof(s_state));
    xTaskCreate(alerts_task, "tf_alerts", 12288, nullptr, 3, &s_task);
}

char *alerts_config_json()
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cJSON *o = cfg_to_json(s_cfg, false);
    cJSON_AddStringToObject(o, "status", s_status);
    xSemaphoreGive(s_mtx);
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
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cfg_t c = s_cfg;
    xSemaphoreGive(s_mtx);
    char old_pass[sizeof(c.pass)];
    strlcpy(old_pass, c.pass, sizeof(old_pass));
    c.pass[0] = 0;
    cfg_from_json(o, c, true);
    cJSON_Delete(o);
    if (!c.pass[0]) {
        strlcpy(c.pass, old_pass, sizeof(c.pass)); // leer = unverändert
    }
    if (c.port < 1 || c.port > 65535) {
        snprintf(err, err_len, "Ungültiger Port");
        return ESP_ERR_INVALID_ARG;
    }
    if (c.delay_min < 0) c.delay_min = 0;
    if (c.enabled && (!c.host[0] || !c.from[0] || !c.to[0])) {
        snprintf(err, err_len, "Zum Aktivieren bitte Server, Absender und Empfänger ausfüllen.");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t res = store_cfg(c);
    if (res != ESP_OK) {
        snprintf(err, err_len, "Speichern fehlgeschlagen");
        return res;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_cfg = c;
    xSemaphoreGive(s_mtx);
    return ESP_OK;
}

void alerts_send_test()
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}
