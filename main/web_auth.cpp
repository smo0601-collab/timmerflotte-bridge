/*
 * Passwortschutz der Weboberfläche (HTTP Basic Auth)
 *
 * - Benutzername + gesalzener SHA-256-Hash des Passworts im NVS
 * - Solange nichts gesetzt ist, ist die Oberfläche offen und fordert zum Setzen auf
 * - Serielle Konsole:  webpass <benutzer> <passwort>   setzen
 *                      webpass                         zurücksetzen (Schutz aus)
 */
#include "web_auth.h"

#include <string.h>
#include <strings.h>

#include <esp_console.h>
#include <esp_log.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <nvs.h>

static const char *TAG = "web_auth";
static const char *kNs = "tfbridge";

static SemaphoreHandle_t s_mtx;
static bool s_set = false;
static char s_user[33];
static uint8_t s_salt[16];
static uint8_t s_hash[32];

static void hash_password(const uint8_t *salt, const char *password, uint8_t out[32])
{
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, salt, 16);
    mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char *>(password), strlen(password));
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

static bool equal_ct(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) {
        d |= a[i] ^ b[i];
    }
    return d == 0;
}

static void load()
{
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t ulen = sizeof(s_user), slen = sizeof(s_salt), hlen = sizeof(s_hash);
    s_set = nvs_get_str(h, "auth_user", s_user, &ulen) == ESP_OK &&
            nvs_get_blob(h, "auth_salt", s_salt, &slen) == ESP_OK && slen == sizeof(s_salt) &&
            nvs_get_blob(h, "auth_hash", s_hash, &hlen) == ESP_OK && hlen == sizeof(s_hash);
    nvs_close(h);
}

esp_err_t web_auth_set(const char *user, const char *password)
{
    if (!user || !password || strlen(user) == 0 || strlen(user) >= sizeof(s_user) || strchr(user, ':') ||
        strlen(password) < 6 || strlen(password) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t salt[16], hash[32];
    esp_fill_random(salt, sizeof(salt));
    hash_password(salt, password, hash);

    nvs_handle_t h;
    esp_err_t err = nvs_open(kNs, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(h, "auth_user", user);
    nvs_set_blob(h, "auth_salt", salt, sizeof(salt));
    nvs_set_blob(h, "auth_hash", hash, sizeof(hash));
    err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        strlcpy(s_user, user, sizeof(s_user));
        memcpy(s_salt, salt, sizeof(salt));
        memcpy(s_hash, hash, sizeof(hash));
        s_set = true;
        xSemaphoreGive(s_mtx);
        ESP_LOGI(TAG, "Zugangsdaten für Benutzer '%s' gesetzt", user);
    }
    return err;
}

void web_auth_clear()
{
    nvs_handle_t h;
    if (nvs_open(kNs, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "auth_user");
        nvs_erase_key(h, "auth_salt");
        nvs_erase_key(h, "auth_hash");
        nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_set = false;
    memset(s_user, 0, sizeof(s_user));
    xSemaphoreGive(s_mtx);
    ESP_LOGW(TAG, "Passwortschutz entfernt – Weboberfläche ist offen");
}

bool web_auth_is_set()
{
    return s_set;
}

static bool credentials_ok(const char *user, const char *password)
{
    uint8_t hash[32];
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    hash_password(s_salt, password, hash);
    const bool ok = strcmp(user, s_user) == 0 && equal_ct(hash, s_hash, sizeof(hash));
    xSemaphoreGive(s_mtx);
    return ok;
}

/* Ändernde Aufrufe nur von der eigenen Oberfläche: Fremde Webseiten könnten sonst über den bereits
 * angemeldeten Browser z. B. Sensoren löschen. Programme ohne "Origin" (curl & Co.) sind nicht betroffen. */
static bool same_origin(httpd_req_t *req)
{
    if (req->method != HTTP_POST || httpd_req_get_hdr_value_len(req, "Origin") == 0) {
        return true;
    }
    char origin[128], host[96];
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    const char *p = strstr(origin, "://");
    return p && strcasecmp(p + 3, host) == 0;
}

bool web_auth_check(httpd_req_t *req)
{
    if (!same_origin(req)) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "Aufruf von einer fremden Webseite abgelehnt");
        return false;
    }
    if (!s_set) {
        return true;
    }
    char header[160] = {0};
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) == ESP_OK &&
        strncmp(header, "Basic ", 6) == 0) {
        unsigned char decoded[110] = {0};
        size_t len = 0;
        if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &len,
                                  reinterpret_cast<const unsigned char *>(header + 6), strlen(header + 6)) == 0) {
            decoded[len] = 0;
            char *colon = strchr(reinterpret_cast<char *>(decoded), ':');
            if (colon) {
                *colon = 0;
                if (credentials_ok(reinterpret_cast<char *>(decoded), colon + 1)) {
                    return true;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(800)); // bremst Passwort-Rateversuche
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"TIMMERFLOTTE Bridge\", charset=\"UTF-8\"");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "Anmeldung erforderlich");
    return false;
}

/* ------------------------------------------------- Konsolenbefehl */

static int webpass_cmd(int argc, char **argv)
{
    if (argc == 1) {
        web_auth_clear();
        printf("Passwortschutz entfernt. Neues Passwort in der Weboberfläche oder mit 'webpass <benutzer> <passwort>' setzen.\n");
        return 0;
    }
    if (argc == 3) {
        if (web_auth_set(argv[1], argv[2]) == ESP_OK) {
            printf("Zugangsdaten gesetzt.\n");
            return 0;
        }
        printf("Ungültig: Benutzername ohne ':', Passwort 6–64 Zeichen.\n");
        return 1;
    }
    printf("Aufruf: webpass <benutzer> <passwort>   |   webpass  (Schutz entfernen)\n");
    return 1;
}

void web_auth_init()
{
    s_mtx = xSemaphoreCreateMutex();
    load();
    if (s_set) {
        ESP_LOGI(TAG, "Weboberfläche ist passwortgeschützt (Benutzer '%s')", s_user);
    } else {
        ESP_LOGW(TAG, "Weboberfläche ist NICHT passwortgeschützt");
    }

    esp_console_cmd_t cmd = {};
    cmd.command = "webpass";
    cmd.help = "Zugang zur Weboberfläche: 'webpass <benutzer> <passwort>' setzen, 'webpass' entfernen";
    cmd.func = webpass_cmd;
    esp_console_cmd_register(&cmd);
}
