#pragma once

#include <esp_err.h>
#include <stdint.h>

/** Lädt die Einstellungen und startet den Prüf-Task (jede Minute und bei alerts_kick()). */
void alerts_init();

/** Einstellungen als JSON (ohne Passwort). Aufrufer gibt mit free() frei. */
char *alerts_config_json();

/** Speichert Einstellungen aus JSON. Leeres/fehlendes "pass" behält das alte Passwort. */
esp_err_t alerts_save_json(const char *json, char *err, size_t err_len);

/** Löst eine Testmail aus (asynchron, Ergebnis über alerts_config_json -> "status"). */
void alerts_send_test();

/** Testet Wordclock und/oder Alarm-Adressen für einen Sensor (0 = erster Wassersensor).
 *  mode: 0 = beides, 1 = nur Wordclock, 2 = nur Adressen */
void alerts_test_hook(bool on, uint64_t node_id, int mode);

/** Sofort neu prüfen (z. B. wenn ein Wasser-/Türsensor seinen Zustand ändert). */
void alerts_kick();
