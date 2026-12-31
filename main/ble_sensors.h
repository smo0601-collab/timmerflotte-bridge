#pragma once

#include <esp_err.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Bluetooth-Sensoren (SwitchBot-Thermometer): Die Bridge hört nur die Rundsendungen mit,
 * es gibt keine Kopplung. Ohne eingetragenen Sensor bleibt der Bluetooth-Empfang aus.
 */

/** Startet die Hintergrundaufgabe. Nach dem Matter-Start aufrufen. */
void ble_sensors_init();

/** Beendet eine laufende Bluetooth-Suche sofort, damit das Matter-Pairing den Funk bekommt. */
void ble_sensors_yield();

/** Suche nach neuen Sensoren starten (60 s) bzw. beenden. */
esp_err_t ble_search_start(char *err, size_t err_len);
void ble_search_stop();

/** {"searching":bool,"left_s":n,"found":[{"mac","model","temp","hum","battery","rssi","outdoor","known"}]}, free() nach Gebrauch */
char *ble_search_json();

/** Trägt einen bei der Suche gefundenen Sensor ein. outdoor: -1 = nach Modell entscheiden. */
esp_err_t ble_search_add(uint64_t mac, const char *name, int outdoor, char *err, size_t err_len);
