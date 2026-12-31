#pragma once

#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

#define TF_MAX_NODES 16
#define TF_NAME_LEN 24
#define TF_HISTORY_LEN 288 // 24 h bei 5-Minuten-Abstand

typedef enum : uint8_t {
    TF_TYPE_CLIMATE = 0, // TIMMERFLOTTE: Temperatur + Luftfeuchte
    TF_TYPE_CONTACT = 1, // MYGGBETT: Tür/Fenster (Boolean State: true = geschlossen)
    TF_TYPE_LEAK = 2,    // KLIPPBOK: Wasser (Boolean State: true = Wasser erkannt)
} tf_type_t;

/** Lädt gespeicherte Sensoren, registriert Pairing-Callbacks, startet Timer.
 *  Muss nach dem Initialisieren des Matter-Controllers aufgerufen werden. */
void sensors_init();

/** Startet das Pairing eines TIMMERFLOTTE (QR-Inhalt "MT:..." oder 11/21-stelliger Code). */
esp_err_t sensors_pair(const char *setup_code, const char *name, uint8_t type, char *err_msg, size_t err_len);

/** Bricht ein laufendes Pairing ab (Suche oder Einrichtung). */
esp_err_t sensors_pair_cancel();

esp_err_t sensors_rename(uint64_t node_id, const char *name);
esp_err_t sensors_remove(uint64_t node_id);

/** Außensensor: Feuchte-/Temperaturmeldungen gelten nicht (draußen sind 90 % oder 0 °C normal). */
esp_err_t sensors_set_outdoor(uint64_t node_id, bool outdoor);

/* ---- Bluetooth-Sensoren (SwitchBot, siehe ble_sensors.h) ---- */

/** Trägt einen Bluetooth-Sensor ein. Die ID wird aus der MAC-Adresse gebildet. */
esp_err_t sensors_ble_add(uint64_t mac, const char *name, bool outdoor, char *err_msg, size_t err_len);
bool sensors_ble_known(uint64_t mac);
/** Neue Messwerte; unbekannte Geräte werden ignoriert. battery in %, -1 = nicht enthalten. */
void sensors_ble_report(uint64_t mac, bool has_values, int16_t temp, uint16_t hum, int8_t battery, int8_t rssi);
/** Zählt Bluetooth-Sensoren: gesamt, seit since_us nicht gehört, Batteriestand älter als 1 h. */
void sensors_ble_pending(int64_t since_us, int *total, int *missing, int *no_battery);
/** Läuft gerade ein Matter-Pairing? */
bool sensors_pairing_busy();

/** JSON-Strings (malloc, Aufrufer muss free() aufrufen). */
char *sensors_state_json();
/** range: "day" (5-min-Werte aus RAM), "week"/"month" (Stundenwerte), "year" (Tageswerte) */
char *sensors_history_json(uint64_t node_id, const char *range);

/** Zustandswechsel eines Tür-/Wassersensors: {"events":[[unix,zustand],...]}, aufsteigend. free() nach Gebrauch. */
char *sensors_events_json(uint64_t node_id);

typedef struct {
    uint64_t node_id;
    char name[TF_NAME_LEN];
    bool temp_valid, hum_valid, batt_valid;
    float temp, hum, battery; // °C, %, %
    int64_t age_s;            // Sekunden seit letzter Meldung, -1 = nie
    uint8_t type;             // tf_type_t
    bool outdoor;             // Außensensor
    bool bool_valid, bool_state;
    int64_t offline_s;        // Sekunden ohne Funkverbindung, 0 = verbunden
    int64_t bool_age_s;       // Sekunden seit letzter Zustandsänderung, -1 = unbekannt
} tf_snapshot_t;

/** Kopiert den aktuellen Zustand aller Sensoren. Rückgabe: Anzahl. */
int sensors_snapshot(tf_snapshot_t *out, int max);

bool sensors_get_name(uint64_t node_id, char *name, size_t len);
