/*
 * TIMMERFLOTTE-Bridge – SwitchBot-Thermometer per Bluetooth
 *
 * WLAN und Bluetooth teilen sich im ESP32-S3 einen Empfänger, und Matter braucht Bluetooth zum
 * Koppeln. Deshalb wird nicht dauernd gelauscht: einmal pro Minute für höchstens 12 Sekunden,
 * mit halber Empfangszeit, und nur bis jeder eingetragene Sensor gehört wurde.
 */
#include "ble_sensors.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <host/ble_gap.h>
#include <host/ble_hs.h>

#include "sensor_manager.h"
#include "switchbot.h"

static const char *TAG = "ble_sensors";

namespace {

constexpr int64_t kSecond = 1000000LL;
constexpr int64_t kSearchTime = 60 * kSecond;
constexpr int64_t kBurstTime = 12 * kSecond;
constexpr int64_t kPause = 60 * kSecond;       // alle Sensoren gehört
constexpr int64_t kPauseMissing = 20 * kSecond; // mindestens einer fehlt
constexpr int64_t kBatteryRetry = 600 * kSecond;
constexpr int64_t kAfterPairing = 10 * kSecond;
constexpr int kMaxFound = 12;

struct found_t {
    uint64_t mac;
    char type; // 0 = Modell noch unbekannt (Antwort auf die aktive Suche fehlt noch)
    bool has_values;
    int16_t temp;
    uint16_t hum;
    int8_t battery;
    int8_t rssi;
    int64_t seen_us;
};

SemaphoreHandle_t s_gap_mtx;  // schützt Start/Stopp des Empfangs
SemaphoreHandle_t s_mtx;      // schützt s_found und s_search_until
volatile bool s_scanning;     // Empfang läuft und gehört uns (nicht Matter)
volatile uint32_t s_scan_no;  // laufende Nummer, damit ein spätes Ende-Ereignis nicht den nächsten Lauf trifft
found_t s_found[kMaxFound];
int s_found_n;
int64_t s_search_until;       // 0 = keine Suche

void lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
void unlock() { xSemaphoreGive(s_mtx); }

bool searching()
{
    lock();
    const bool on = s_search_until != 0 && esp_timer_get_time() < s_search_until;
    unlock();
    return on;
}

uint64_t addr_to_mac(const ble_addr_t &a)
{
    uint64_t m = 0;
    for (int i = 5; i >= 0; i--) {
        m = (m << 8) | a.val[i];
    }
    return m;
}

void remember_found(uint64_t mac, const sb_adv_t &a, int8_t rssi)
{
    lock();
    found_t *f = nullptr;
    for (int i = 0; i < s_found_n; i++) {
        if (s_found[i].mac == mac) f = &s_found[i];
    }
    if (!f && s_found_n < kMaxFound) {
        f = &s_found[s_found_n++];
        memset(f, 0, sizeof(*f));
        f->mac = mac;
        f->battery = -1;
    }
    if (f) {
        if (a.has_service) {
            f->type = a.type;
            if (a.battery >= 0) f->battery = a.battery;
        }
        if (a.has_values) {
            f->has_values = true;
            f->temp = a.temp;
            f->hum = a.hum;
        }
        f->rssi = rssi;
        f->seen_us = esp_timer_get_time();
    }
    unlock();
}

/* Läuft in der Bluetooth-Aufgabe. */
int on_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        if (reinterpret_cast<uintptr_t>(arg) == s_scan_no) {
            s_scanning = false;
        }
        return 0;
    }
    if (event->type != BLE_GAP_EVENT_DISC) {
        return 0;
    }
    sb_adv_t a;
    if (!sb_parse(event->disc.data, event->disc.length_data, &a)) {
        return 0;
    }
    const uint64_t mac = addr_to_mac(event->disc.addr);
    if (a.has_mac && a.mac != mac) {
        return 0; // Kennung im Paket passt nicht zum Absender
    }
    const int8_t rssi = event->disc.rssi == 127 ? 0 : event->disc.rssi;
    sensors_ble_report(mac, a.has_values, a.temp, a.hum, a.battery, rssi);
    if (searching()) {
        remember_found(mac, a, rssi);
    }
    return 0;
}

bool scan_start(bool active, int64_t duration_us)
{
    xSemaphoreTake(s_gap_mtx, portMAX_DELAY);
    bool ok = false;
    uint8_t own = 0;
    if (!s_scanning && !sensors_pairing_busy() && ble_hs_synced() && !ble_gap_disc_active() &&
        !ble_gap_conn_active() && ble_hs_id_infer_auto(0, &own) == 0) {
        struct ble_gap_disc_params p = {};
        p.itvl = 160;  // 100 ms
        p.window = 80; // davon 50 ms Empfang, der Rest bleibt für das WLAN
        p.passive = active ? 0 : 1;
        p.filter_duplicates = 0;
        const uint32_t no = s_scan_no + 1;
        s_scan_no = no;
        s_scanning = true;
        const int rc = ble_gap_disc(own, static_cast<int32_t>(duration_us / 1000), &p, on_gap_event,
                                    reinterpret_cast<void *>(static_cast<uintptr_t>(no)));
        if (rc != 0) {
            s_scanning = false;
            ESP_LOGW(TAG, "Bluetooth-Empfang startet nicht (%d)", rc);
        } else {
            ok = true;
        }
    }
    xSemaphoreGive(s_gap_mtx);
    return ok;
}

void scan_stop()
{
    xSemaphoreTake(s_gap_mtx, portMAX_DELAY);
    if (s_scanning) {
        ble_gap_disc_cancel();
        s_scanning = false;
    }
    xSemaphoreGive(s_gap_mtx);
}

void scan_task(void *)
{
    int64_t next_burst = esp_timer_get_time() + 20 * kSecond; // WLAN und Thread zuerst starten lassen
    int64_t burst_start = 0;
    int64_t next_battery = 0;
    bool in_burst = false, burst_active = false, was_search = false;
    int misses = 0;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(500));
        const int64_t now = esp_timer_get_time();

        if (sensors_pairing_busy()) {
            scan_stop();
            in_burst = false;
            next_burst = now + kAfterPairing;
            continue;
        }

        const bool search = searching();
        if (search != was_search) { // zwischen Suche und Normalbetrieb neu starten
            scan_stop();
            in_burst = false;
            next_burst = now;
            was_search = search;
        }
        if (search) {
            if (!s_scanning) {
                scan_start(true, kSearchTime);
            }
            continue;
        }

        if (in_burst) {
            int total = 0, missing = 0, no_battery = 0;
            sensors_ble_pending(burst_start, &total, &missing, &no_battery);
            const bool complete = missing == 0 && !(burst_active && no_battery);
            if (!complete && s_scanning && now - burst_start < kBurstTime) {
                continue;
            }
            scan_stop();
            in_burst = false;
            misses = missing ? misses + 1 : 0;
            if (burst_active) {
                next_battery = now + kBatteryRetry;
            }
            next_burst = now + (missing && misses < 10 ? kPauseMissing : kPause);
            continue;
        }

        if (now < next_burst) {
            continue;
        }
        int total = 0, missing = 0, no_battery = 0;
        sensors_ble_pending(now, &total, &missing, &no_battery);
        if (total == 0) {
            next_burst = now + 2 * kSecond; // nichts zu tun, Empfang bleibt aus
            continue;
        }
        // Passiv lauschen schont die Sensorbatterie; aktiv nur für den Batteriestand und nach Aussetzern
        burst_active = (no_battery && now >= next_battery) || misses >= 2;
        burst_start = now;
        if (scan_start(burst_active, kBurstTime + 2 * kSecond)) {
            in_burst = true;
        } else {
            next_burst = now + 5 * kSecond;
        }
    }
}

} // namespace

void ble_sensors_init()
{
    if (s_mtx) {
        return;
    }
    s_gap_mtx = xSemaphoreCreateMutex();
    s_mtx = xSemaphoreCreateMutex();
    if (!s_gap_mtx || !s_mtx || xTaskCreate(scan_task, "tf_ble", 4096, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Kein Speicher für die Bluetooth-Sensoren");
    }
}

void ble_sensors_yield()
{
    if (s_mtx) {
        ble_search_stop();
        scan_stop();
    }
}

esp_err_t ble_search_start(char *err, size_t err_len)
{
    if (!s_mtx || !ble_hs_synced()) {
        snprintf(err, err_len, "Bluetooth ist noch nicht bereit. Bitte kurz warten.");
        return ESP_ERR_INVALID_STATE;
    }
    if (sensors_pairing_busy()) {
        snprintf(err, err_len, "Gerade wird ein IKEA-Sensor verbunden. Bitte danach erneut suchen.");
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    s_found_n = 0;
    s_search_until = esp_timer_get_time() + kSearchTime;
    unlock();
    return ESP_OK;
}

void ble_search_stop()
{
    if (!s_mtx) {
        return;
    }
    lock();
    s_search_until = 0;
    unlock();
}

char *ble_search_json()
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    int64_t left = 0;
    if (s_mtx) {
        found_t *copy = static_cast<found_t *>(malloc(sizeof(s_found)));
        int n = 0;
        lock();
        if (s_search_until) {
            left = s_search_until - esp_timer_get_time();
        }
        if (copy) {
            memcpy(copy, s_found, sizeof(s_found));
            n = s_found_n;
        }
        unlock();
        for (int i = 0; i < n; i++) {
            const found_t &f = copy[i];
            const char *model = sb_model(f.type);
            if (!model || !f.has_values) {
                continue; // kein Thermometer oder noch unvollständig
            }
            cJSON *o = cJSON_CreateObject();
            char mac[16];
            snprintf(mac, sizeof(mac), "%012" PRIX64, f.mac);
            cJSON_AddStringToObject(o, "mac", mac);
            cJSON_AddStringToObject(o, "model", model);
            cJSON_AddNumberToObject(o, "temp", f.temp / 100.0);
            cJSON_AddNumberToObject(o, "hum", f.hum / 100.0);
            if (f.battery >= 0) {
                cJSON_AddNumberToObject(o, "battery", f.battery);
            } else {
                cJSON_AddNullToObject(o, "battery");
            }
            cJSON_AddNumberToObject(o, "rssi", f.rssi);
            cJSON_AddBoolToObject(o, "outdoor", f.type == 'w');
            cJSON_AddBoolToObject(o, "known", sensors_ble_known(f.mac));
            cJSON_AddItemToArray(arr, o);
        }
        free(copy);
    }
    cJSON_AddBoolToObject(root, "searching", left > 0);
    cJSON_AddNumberToObject(root, "left_s", left > 0 ? static_cast<double>(left / kSecond) : 0);
    cJSON_AddItemToObject(root, "found", arr);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

esp_err_t ble_search_add(uint64_t mac, const char *name, int outdoor, char *err, size_t err_len)
{
    found_t f = {};
    if (s_mtx) {
        lock();
        for (int i = 0; i < s_found_n; i++) {
            if (s_found[i].mac == mac) f = s_found[i];
        }
        unlock();
    }
    if (!f.mac || !sb_model(f.type)) {
        snprintf(err, err_len, "Sensor nicht in der Liste. Bitte erneut suchen.");
        return ESP_ERR_NOT_FOUND;
    }
    const esp_err_t res = sensors_ble_add(mac, name, outdoor < 0 ? f.type == 'w' : outdoor != 0, err, err_len);
    if (res == ESP_OK) {
        ESP_LOGI(TAG, "%s %012" PRIX64 " hinzugefügt", sb_model(f.type), mac);
        // Werte aus der Suche sofort anzeigen
        sensors_ble_report(mac, f.has_values, f.temp, f.hum, f.battery, f.rssi);
    }
    return res;
}
