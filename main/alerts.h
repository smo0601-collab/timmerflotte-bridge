#pragma once

#include <esp_err.h>

/** Lädt die Einstellungen und startet den Prüf-Task (jede Minute). */
void alerts_init();

/** Einstellungen als JSON (ohne Passwort). Aufrufer gibt mit free() frei. */
char *alerts_config_json();

/** Speichert Einstellungen aus JSON. Leeres/fehlendes "pass" behält das alte Passwort. */
esp_err_t alerts_save_json(const char *json, char *err, size_t err_len);

/** Löst eine Testmail aus (asynchron, Ergebnis über alerts_config_json -> "status"). */
void alerts_send_test();

/** Testet die „Aktion bei Alarm“: on = Alarm-URLs, sonst Entwarnungs-URLs. */
void alerts_test_hook(bool on);
