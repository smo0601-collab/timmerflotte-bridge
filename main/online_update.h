#pragma once
/*
 * Online-Update über WLAN: Die Bridge fragt das neueste Release auf GitHub ab
 * (smo0601-collab/timmerflotte-bridge) und installiert die Firmware selbst per HTTPS.
 */
#include <esp_err.h>

/** Startet die automatische Prüfung (nach dem Start und alle 12 Stunden). */
void online_update_init();
/** Prüfung jetzt anstoßen (läuft im Hintergrund). */
void online_update_check_now();
/** Installation der gefundenen Version starten. */
esp_err_t online_update_install(char *err, size_t err_len);
/** Zustand als JSON. cJSON_free() nach Gebrauch. */
char *online_update_json();
