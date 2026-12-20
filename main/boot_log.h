#pragma once
/*
 * Startprotokoll: Jeder Start wird mit Neustartgrund, erreichter Stufe und Laufzeit
 * im NVS festgehalten (letzte 12 Starts). So lässt sich auch ohne PC-Verbindung
 * nachvollziehen, wie weit die Bridge z. B. an einem USB-Netzteil gekommen ist.
 */
#include <stdint.h>

enum boot_stage_t : uint8_t {
    BOOT_STAGE_APP = 1,      // Programm gestartet
    BOOT_STAGE_MATTER = 2,   // Matter/Thread/BLE gestartet
    BOOT_STAGE_WIFI = 3,     // WLAN eingeschaltet
    BOOT_STAGE_IP = 4,       // mit WLAN verbunden
    BOOT_STAGE_WEB = 5,      // Weboberfläche läuft
    BOOT_STAGE_STABLE = 6,   // 2 Minuten stabil
};

/** Neuen Eintrag anlegen (früh in app_main, nach nvs_flash_init). */
void boot_log_start();
/** Erreichte Stufe festhalten (jede Stufe einzeln). */
void boot_log_stage(boot_stage_t stage);
/** WLAN-Verbindung abgebrochen/gescheitert: Grund (wifi_err_reason_t) festhalten. */
void boot_log_wifi_fail(uint8_t reason);
/** JSON-Array der letzten Starts (neueste zuerst). cJSON_free() nach Gebrauch. */
char *boot_log_json();
