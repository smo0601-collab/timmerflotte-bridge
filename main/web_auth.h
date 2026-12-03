#pragma once

#include <esp_err.h>
#include <esp_http_server.h>

/** Lädt die Zugangsdaten aus dem NVS und registriert den Konsolenbefehl "webpass". */
void web_auth_init();

/** true, wenn Benutzername/Passwort gesetzt sind. */
bool web_auth_is_set();

/** Prüft HTTP-Basic-Auth. Bei false wurde bereits 401 gesendet – Handler muss sofort zurückkehren. */
bool web_auth_check(httpd_req_t *req);

/** Setzt neue Zugangsdaten (Passwort wird gesalzen als SHA-256 gespeichert). */
esp_err_t web_auth_set(const char *user, const char *password);

/** Löscht die Zugangsdaten (Oberfläche ist danach wieder offen). */
void web_auth_clear();
