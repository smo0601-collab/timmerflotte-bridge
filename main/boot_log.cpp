#include "boot_log.h"

#include <string.h>

#include <cJSON.h>
#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <nvs.h>

namespace {

const char *TAG = "bootlog2";
constexpr int kEntries = 12;

struct entry_t {
    uint32_t boot_no;
    uint8_t reason;     // esp_reset_reason_t
    uint8_t stages;     // Bit (1 << boot_stage_t) je erreichter Stufe
    uint8_t usb;        // 1 = USB-Host (PC) war beim letzten Eintrag verbunden
    uint8_t wifi_fail;  // letzter WLAN-Fehlergrund (0 = keiner)
    uint32_t uptime_s;
    uint16_t wifi_fails; // Anzahl gescheiterter Verbindungsversuche
    uint16_t ip_at_s;    // Sekunden bis zur WLAN-Verbindung (0 = nie)
};

struct log_t {
    uint32_t next_no;
    uint8_t head;     // Index des aktuellen Eintrags
    uint8_t pad[3];
    entry_t e[kEntries];
};

log_t s_log;
bool s_ready = false;
SemaphoreHandle_t s_mtx;
esp_timer_handle_t s_timer;

void save_locked()
{
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "bootlog2", &s_log, sizeof(s_log));
        nvs_commit(h);
        nvs_close(h);
    }
}

void update(uint8_t stage)
{
    if (!s_ready) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    entry_t &e = s_log.e[s_log.head];
    e.uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
    if (stage) {
        e.stages |= static_cast<uint8_t>(1u << stage);
        if (stage == BOOT_STAGE_IP && !e.ip_at_s) {
            e.ip_at_s = static_cast<uint16_t>(e.uptime_s ? e.uptime_s : 1);
        }
    }
    e.usb = usb_serial_jtag_is_connected() ? 1 : 0;
    save_locked();
    xSemaphoreGive(s_mtx);
}

// Laufzeit regelmäßig festhalten: in den ersten 3 Minuten alle 15 s, danach alle 10 min
void heartbeat_cb(void *)
{
    const int64_t up = esp_timer_get_time() / 1000000;
    if (up >= 120) {
        update(BOOT_STAGE_STABLE);
    } else {
        update(0);
    }
    if (up >= 180) {
        esp_timer_stop(s_timer);
        esp_timer_start_periodic(s_timer, 600ULL * 1000 * 1000);
    }
}

const char *reason_text(uint8_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "Strom eingeschaltet";
    case ESP_RST_SW: return "Software-Neustart";
    case ESP_RST_PANIC: return "Absturz";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "Watchdog";
    case ESP_RST_BROWNOUT: return "Einschalten/Unterspannung";
    case ESP_RST_EXT: return "Reset-Taste";
    case ESP_RST_USB: return "über USB";
    case ESP_RST_DEEPSLEEP: return "Tiefschlaf";
    default: return "unbekannt";
    }
}

const char *wifi_reason_text(uint8_t r)
{
    switch (r) {
    case 0: return "";
    case 2: case 15: case 204: return "Passwort/Anmeldung abgelehnt";
    case 201: return "WLAN nicht gefunden";
    case 202: return "Anmeldung fehlgeschlagen";
    case 203: return "Zuordnung fehlgeschlagen";
    case 200: return "Signal verloren (Beacon-Timeout)";
    case 8: return "vom Router getrennt";
    case 6: case 7: return "Router kannte die Verbindung nicht mehr";
    case 4: case 205: return "Zeitüberschreitung";
    default: return "Fehler";
    }
}

const char *stage_text(uint8_t s)
{
    switch (s) {
    case BOOT_STAGE_APP: return "Programm gestartet";
    case BOOT_STAGE_MATTER: return "Funk-Stack gestartet";
    case BOOT_STAGE_WIFI: return "WLAN eingeschaltet";
    case BOOT_STAGE_IP: return "mit WLAN verbunden";
    case BOOT_STAGE_WEB: return "Weboberfläche lief";
    case BOOT_STAGE_STABLE: return "lief stabil";
    default: return "–";
    }
}

} // namespace

void boot_log_start()
{
    s_mtx = xSemaphoreCreateMutex();
    nvs_handle_t h;
    size_t len = sizeof(s_log);
    memset(&s_log, 0, sizeof(s_log));
    if (nvs_open("tfbridge", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "bootlog2", &s_log, &len) != ESP_OK || len != sizeof(s_log)) {
            memset(&s_log, 0, sizeof(s_log));
        }
        nvs_close(h);
    }
    s_log.next_no++;
    s_log.head = static_cast<uint8_t>((s_log.head + 1) % kEntries);
    entry_t &e = s_log.e[s_log.head];
    memset(&e, 0, sizeof(e));
    e.boot_no = s_log.next_no;
    e.reason = static_cast<uint8_t>(esp_reset_reason());
    e.stages = 1u << BOOT_STAGE_APP;
    s_ready = true;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    save_locked();
    xSemaphoreGive(s_mtx);
    ESP_LOGI(TAG, "Start Nr. %u (%s)", static_cast<unsigned>(e.boot_no), reason_text(e.reason));

    const esp_timer_create_args_t args = {.callback = heartbeat_cb, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK,
                                          .name = "bootlog2", .skip_unhandled_events = true};
    if (esp_timer_create(&args, &s_timer) == ESP_OK) {
        esp_timer_start_periodic(s_timer, 15ULL * 1000 * 1000);
    }
}

void boot_log_stage(boot_stage_t stage)
{
    update(stage);
}

void boot_log_wifi_fail(uint8_t reason)
{
    if (!s_ready) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    entry_t &e = s_log.e[s_log.head];
    e.wifi_fail = reason;
    if (e.wifi_fails < 65535) e.wifi_fails++;
    // nicht bei jedem Fehlversuch ins Flash schreiben: 1., 2., 5., 10., dann jeder 20.
    const uint16_t n = e.wifi_fails;
    const bool save = n <= 2 || n == 5 || n == 10 || n % 20 == 0;
    if (save) save_locked();
    xSemaphoreGive(s_mtx);
}

char *boot_log_json()
{
    cJSON *a = cJSON_CreateArray();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (int k = 0; k < kEntries; k++) {
        const entry_t &e = s_log.e[(s_log.head + kEntries - k) % kEntries];
        if (!e.boot_no) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "no", e.boot_no);
        cJSON_AddStringToObject(o, "reason", reason_text(e.reason));
        // höchste erreichte Stufe vor „stabil“ + ob stabil
        uint8_t top = 0;
        for (uint8_t st = BOOT_STAGE_APP; st <= BOOT_STAGE_WEB; st++) {
            if (e.stages & (1u << st)) top = st;
        }
        cJSON_AddStringToObject(o, "stage", stage_text(top));
        cJSON_AddNumberToObject(o, "stage_no", top);
        cJSON_AddBoolToObject(o, "stable", (e.stages & (1u << BOOT_STAGE_STABLE)) != 0);
        cJSON_AddNumberToObject(o, "ip_at_s", e.ip_at_s);
        cJSON_AddNumberToObject(o, "wifi_fails", e.wifi_fails);
        cJSON_AddNumberToObject(o, "wifi_reason", e.wifi_fail);
        cJSON_AddStringToObject(o, "wifi_reason_text", wifi_reason_text(e.wifi_fail));
        cJSON_AddNumberToObject(o, "up_s", e.uptime_s);
        cJSON_AddBoolToObject(o, "usb", e.usb != 0);
        cJSON_AddBoolToObject(o, "current", k == 0);
        cJSON_AddItemToArray(a, o);
    }
    xSemaphoreGive(s_mtx);
    char *s = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return s;
}
