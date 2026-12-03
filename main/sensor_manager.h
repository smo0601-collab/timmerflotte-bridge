#pragma once

#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

#define TF_MAX_NODES 8
#define TF_NAME_LEN 24
#define TF_HISTORY_LEN 288 // 24 h bei 5-Minuten-Abstand

/** Lädt gespeicherte Sensoren, registriert Pairing-Callbacks, startet Timer.
 *  Muss nach dem Initialisieren des Matter-Controllers aufgerufen werden. */
void sensors_init();

/** Startet das Pairing eines TIMMERFLOTTE (QR-Inhalt "MT:..." oder 11/21-stelliger Code). */
esp_err_t sensors_pair(const char *setup_code, const char *name, char *err_msg, size_t err_len);

esp_err_t sensors_rename(uint64_t node_id, const char *name);
esp_err_t sensors_remove(uint64_t node_id);

/** JSON-Strings (malloc, Aufrufer muss free() aufrufen). */
char *sensors_state_json();
/** range: "day" (5-min-Werte aus RAM), "week"/"month" (Stundenwerte), "year" (Tageswerte) */
char *sensors_history_json(uint64_t node_id, const char *range);

typedef struct {
    uint64_t node_id;
    char name[TF_NAME_LEN];
    bool temp_valid, hum_valid, batt_valid;
    float temp, hum, battery; // °C, %, %
    int64_t age_s;            // Sekunden seit letzter Meldung, -1 = nie
} tf_snapshot_t;

/** Kopiert den aktuellen Zustand aller Sensoren. Rückgabe: Anzahl. */
int sensors_snapshot(tf_snapshot_t *out, int max);

bool sensors_get_name(uint64_t node_id, char *name, size_t len);
