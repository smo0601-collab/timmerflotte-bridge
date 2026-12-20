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

const char *TAG = "bootlog";
constexpr int kEntries = 12;

struct entry_t {
    uint32_t boot_no;
    uint8_t reason;   // esp_reset_reason_t
    uint8_t stage;    // boot_stage_t
    uint8_t usb;      // 1 = USB-Host (PC) war beim letzten Eintrag verbunden
    uint8_t pad;
    uint32_t uptime_s;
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
        nvs_set_blob(h, "bootlog", &s_log, sizeof(s_log));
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
    if (stage > e.stage) {
        e.stage = stage;
    }
    e.uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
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
    case ESP_RST_BROWNOUT: return "Unterspannung";
    case ESP_RST_EXT: return "Reset-Taste";
    case ESP_RST_USB: return "über USB";
    case ESP_RST_DEEPSLEEP: return "Tiefschlaf";
    default: return "unbekannt";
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
        if (nvs_get_blob(h, "bootlog", &s_log, &len) != ESP_OK || len != sizeof(s_log)) {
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
    e.stage = BOOT_STAGE_APP;
    s_ready = true;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    save_locked();
    xSemaphoreGive(s_mtx);
    ESP_LOGI(TAG, "Start Nr. %u (%s)", static_cast<unsigned>(e.boot_no), reason_text(e.reason));

    const esp_timer_create_args_t args = {.callback = heartbeat_cb, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK,
                                          .name = "bootlog", .skip_unhandled_events = true};
    if (esp_timer_create(&args, &s_timer) == ESP_OK) {
        esp_timer_start_periodic(s_timer, 15ULL * 1000 * 1000);
    }
}

void boot_log_stage(boot_stage_t stage)
{
    update(stage);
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
        cJSON_AddStringToObject(o, "stage", stage_text(e.stage));
        cJSON_AddNumberToObject(o, "stage_no", e.stage);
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
