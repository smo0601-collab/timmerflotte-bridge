/*
 * TIMMERFLOTTE-Bridge – Sensorverwaltung
 *
 * - Pairing (Commissioning) neuer Sensoren per BLE ins eigene Thread-Netz
 * - Subscriptions auf Temperatur (0x0402), Luftfeuchte (0x0405), Batterie (0x002F/0x000C)
 * - SwitchBot-Thermometer per Bluetooth (ble_sensors.cpp liefert die Werte)
 * - Messwerte + 24-h-Verlauf im RAM, Sensorliste (ID + Name) im NVS
 *
 * Threading: Alles, was den Matter-Stack anfasst, läuft per ScheduleWork() im CHIP-Task.
 * Die Sensortabelle ist zusätzlich per Mutex geschützt, weil der Webserver sie liest.
 */
#include "sensor_manager.h"
#include "ble_sensors.h"

#include <algorithm>
#include <esp_attr.h>
#include <inttypes.h>
#include "history_store.h"
#include "alerts.h"
#include "thread_network.h"

#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <ctype.h>
#include <inttypes.h>
#include <string.h>
#include <strings.h>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <nvs.h>

#include <esp_matter.h>
#include <esp_matter_controller_client.h>
#include <esp_matter_controller_pairing_command.h>
#include <esp_matter_controller_subscribe_command.h>
#include <lib/core/TLVReader.h>
#include <platform/CHIPDeviceLayer.h>

using namespace esp_matter::controller;

static const char *TAG = "sensors";

namespace {

constexpr uint32_t kClusterTemperature = 0x0402; // Temperature Measurement
constexpr uint32_t kClusterHumidity = 0x0405;    // Relative Humidity Measurement
constexpr uint32_t kClusterPowerSource = 0x002F; // Power Source
constexpr uint32_t kClusterBooleanState = 0x0045; // MYGGBETT (Kontakt), KLIPPBOK (Wasser)
constexpr uint32_t kAttrMeasuredValue = 0x0000;
constexpr uint32_t kAttrStateValue = 0x0000;
constexpr uint32_t kAttrBatPercentRemaining = 0x000C;

constexpr int64_t kSecond = 1000000LL;
constexpr int64_t kRetryIdle = 60 * kSecond;          // erneut versuchen nach Fehlschlag
constexpr int64_t kConnectTimeout = 300 * kSecond;    // CASE-Aufbau hängt
constexpr int64_t kPairingTimeout = 330 * kSecond;    // Commissioning-Default ist 300 s
constexpr int64_t kBleOffline = 900 * kSecond;        // Bluetooth-Sensor 15 min nicht gehört
constexpr int64_t kBleFirstWait = 300 * kSecond;      // nach dem Start so lange „verbinde …“
constexpr uint64_t kBlePrefix = 0xB1ULL << 48;        // Kennung: B1 + MAC-Adresse
constexpr uint8_t kFlagOutdoor = 0x01;
constexpr int16_t kInvalidTemp = INT16_MIN;
constexpr uint16_t kInvalidHum = 0xFFFF;

const char *kNvsNamespace = "tfbridge";

enum sub_state_t { SUB_IDLE, SUB_CONNECTING, SUB_ACTIVE };
enum pair_state_t { PAIR_IDLE, PAIR_RUNNING, PAIR_OK, PAIR_FAILED };

struct node_t {
    bool used;
    uint64_t node_id;
    char name[TF_NAME_LEN];

    bool temp_valid, hum_valid, batt_valid;
    int16_t temp;  // 0,01 °C
    uint16_t hum;  // 0,01 %
    uint8_t batt;  // 0,5 %
    int64_t last_update_us; // 0 = noch nie

    uint8_t type;           // tf_type_t
    bool outdoor;           // Außensensor
    int64_t batt_us;        // letzter Batteriestand (nur Bluetooth)
    bool bool_valid, bool_state;
    int64_t bool_change_us; // letzte Zustandsänderung
    uint32_t ev_last;       // Unix-Zeit des letzten gespeicherten Ereignisses

    sub_state_t sub;
    void *sub_cmd;
    int64_t sub_since_us;
    int64_t lost_us;     // seit wann ohne Verbindung (0 = seit dem Start), nur wenn sub != SUB_ACTIVE
    int8_t rssi;         // dBm am Thread-Empfänger der Bridge, 0 = unbekannt
    uint8_t lqi;         // 0..3

    int16_t hist_t[TF_HISTORY_LEN];
    uint16_t hist_h[TF_HISTORY_LEN];
    uint16_t hist_head;  // nächster Schreibplatz
    uint16_t hist_count;

    // Stundenmittel für den Langzeitspeicher
    uint32_t acc_hour;
    int32_t acc_t_sum, acc_h_sum;
    uint16_t acc_t_cnt, acc_h_cnt;
};

struct hist_job_t {
    bool forget;
    bool fine;
    uint64_t node_id;
    hist_rec_t rec;
};

struct persist_entry_t {
    uint64_t node_id;
    char name[TF_NAME_LEN];
};

struct pairing_t {
    pair_state_t state;
    bool pase_ok;
    bool cancelled;
    uint8_t type;
    char msg[192];
    char code[48];
    char name[TF_NAME_LEN];
    uint64_t node_id;
    int64_t started_us;
};

EXT_RAM_BSS_ATTR node_t s_nodes[TF_MAX_NODES]; // im PSRAM (16 × ~1,3 KB)
pairing_t s_pair;
uint64_t s_next_node_id = 0x1001;
SemaphoreHandle_t s_mtx;
esp_timer_handle_t s_watchdog_timer;
esp_timer_handle_t s_history_timer;
QueueHandle_t s_hist_queue;

bool time_valid(time_t now) { return now > 1700000000; }

void history_writer_task(void *)
{
    hist_job_t job;
    while (true) {
        if (xQueueReceive(s_hist_queue, &job, portMAX_DELAY) == pdTRUE) {
            if (job.forget) {
                history_store_forget(job.node_id);
            } else if (job.fine) {
                history_store_append_fine(job.node_id, &job.rec);
            } else {
                history_store_append(job.node_id, &job.rec);
            }
        }
    }
}

void lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
void unlock() { xSemaphoreGive(s_mtx); }

void set_lost_locked(node_t *n)
{
    if (n->sub == SUB_ACTIVE) n->lost_us = esp_timer_get_time();
}

/* Kopiert einen Namen, ohne ein Umlaut-Zeichen in der Mitte abzuschneiden. */
void copy_name(char *dst, const char *src)
{
    size_t l = strlen(src);
    if (l > TF_NAME_LEN - 1) {
        l = TF_NAME_LEN - 1;
        while (l > 0 && (static_cast<unsigned char>(src[l]) & 0xC0) == 0x80) l--;
    }
    memset(dst, 0, TF_NAME_LEN);
    memcpy(dst, src, l);
}

bool is_ble(uint64_t node_id) { return (node_id >> 48) == (kBlePrefix >> 48); }

int64_t stale_after_us(const node_t &n)
{
    if (is_ble(n.node_id)) {
        return kBleOffline;
    }
    int64_t v = 3LL * CONFIG_TF_SUB_MAX_INTERVAL * kSecond;
    return v > 7200 * kSecond ? v : 7200 * kSecond;
}

node_t *find_node_locked(uint64_t node_id)
{
    for (auto &n : s_nodes) {
        if (n.used && n.node_id == node_id) {
            return &n;
        }
    }
    return nullptr;
}

/* ------------------------------------------------------------------ NVS */

void save_nodes_locked()
{
    persist_entry_t entries[TF_MAX_NODES];
    size_t count = 0;
    for (auto &n : s_nodes) {
        if (n.used) {
            entries[count].node_id = n.node_id;
            memcpy(entries[count].name, n.name, TF_NAME_LEN);
            count++;
        }
    }
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS konnte nicht geöffnet werden");
        return;
    }
    uint8_t types[TF_MAX_NODES] = {0};
    {
        size_t i = 0;
        for (auto &n : s_nodes) {
            if (n.used) types[i++] = n.type;
        }
    }
    uint8_t flags[TF_MAX_NODES] = {0};
    {
        size_t i = 0;
        for (auto &n : s_nodes) {
            if (n.used) flags[i++] = n.outdoor ? kFlagOutdoor : 0;
        }
    }
    if (count > 0) {
        nvs_set_blob(h, "flags", flags, count);
        nvs_set_blob(h, "nodes", entries, count * sizeof(persist_entry_t));
        nvs_set_blob(h, "types", types, count);
    } else {
        nvs_erase_key(h, "nodes");
        nvs_erase_key(h, "types");
        nvs_erase_key(h, "flags");
    }
    nvs_set_u64(h, "next_id", s_next_node_id);
    nvs_commit(h);
    nvs_close(h);
}

void load_nodes()
{
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) {
        return; // erster Start
    }
    persist_entry_t entries[TF_MAX_NODES];
    uint8_t types[TF_MAX_NODES] = {0};
    size_t tsize = sizeof(types);
    nvs_get_blob(h, "types", types, &tsize); // fehlt bei älteren Versionen -> alles Klimasensoren
    uint8_t flags[TF_MAX_NODES] = {0};
    size_t fsize = sizeof(flags);
    nvs_get_blob(h, "flags", flags, &fsize); // fehlt vor v1.10.0 -> alles Innensensoren
    size_t size = sizeof(entries);
    if (nvs_get_blob(h, "nodes", entries, &size) == ESP_OK) {
        size_t count = size / sizeof(persist_entry_t);
        for (size_t i = 0; i < count && i < TF_MAX_NODES; i++) {
            node_t &n = s_nodes[i];
            n.used = true;
            n.node_id = entries[i].node_id;
            memcpy(n.name, entries[i].name, TF_NAME_LEN);
            n.name[TF_NAME_LEN - 1] = 0;
            n.type = i < tsize ? types[i] : static_cast<uint8_t>(TF_TYPE_CLIMATE);
            n.outdoor = (flags[i] & kFlagOutdoor) != 0;
            n.sub = is_ble(n.node_id) ? SUB_CONNECTING : SUB_IDLE;
            ESP_LOGI(TAG, "Gespeicherter Sensor: 0x%" PRIX64 " (%s)", n.node_id, n.name);
        }
    }
    uint64_t next = 0;
    if (nvs_get_u64(h, "next_id", &next) == ESP_OK && next > s_next_node_id) {
        s_next_node_id = next;
    }
    nvs_close(h);

    // Reparatur für Firmware v1.0.0: dort wurde wegen eines esp-matter-Fehlers der Fabric-Index (1)
    // statt der Node-ID gespeichert. Das zuletzt erfolgreiche Pairing ist die zuletzt vergebene ID.
    bool repaired = false;
    for (auto &n : s_nodes) {
        if (n.used && n.node_id < 0x1001 && s_next_node_id > 0x1001) {
            uint64_t fixed = s_next_node_id - 1;
            bool taken = false;
            for (auto &o : s_nodes) {
                taken |= o.used && o.node_id == fixed;
            }
            if (!taken) {
                ESP_LOGW(TAG, "Korrigiere Node-ID 0x%" PRIX64 " -> 0x%" PRIX64 " (%s)", n.node_id, fixed, n.name);
                n.node_id = fixed;
                repaired = true;
            }
        }
    }
    if (repaired) {
        save_nodes_locked();
    }
}

/* ------------------------------------------------------- Subscriptions */

void log_event_locked(node_t *n, bool state);

void on_attribute(uint64_t node_id, const chip::app::ConcreteDataAttributePath &path, chip::TLV::TLVReader *data)
{
    if (!data) {
        return;
    }
    const bool is_null = data->GetType() == chip::TLV::kTLVType_Null;

    lock();
    node_t *n = find_node_locked(node_id);
    if (n) {
        bool known = true;
        if (path.mClusterId == kClusterTemperature && path.mAttributeId == kAttrMeasuredValue) {
            int16_t v = 0;
            if (is_null) {
                n->temp_valid = false;
            } else if (data->Get(v) == CHIP_NO_ERROR) {
                n->temp = v;
                n->temp_valid = true;
            }
        } else if (path.mClusterId == kClusterHumidity && path.mAttributeId == kAttrMeasuredValue) {
            uint16_t v = 0;
            if (is_null) {
                n->hum_valid = false;
            } else if (data->Get(v) == CHIP_NO_ERROR) {
                n->hum = v;
                n->hum_valid = true;
            }
        } else if (path.mClusterId == kClusterBooleanState && path.mAttributeId == kAttrStateValue) {
            bool v = false;
            if (is_null) {
                n->bool_valid = false;
            } else if (data->Get(v) == CHIP_NO_ERROR) {
                if (!n->bool_valid || v != n->bool_state) {
                    n->bool_change_us = esp_timer_get_time();
                    ESP_LOGI(TAG, "%s: Zustand %s", n->name, v ? "true" : "false");
                }
                const bool changed = !n->bool_valid || v != n->bool_state;
                n->bool_state = v;
                n->bool_valid = true;
                if (changed) {
                    alerts_kick(); // Wasser/Tür sofort melden, nicht erst beim Minutentakt
                    log_event_locked(n, v);
                }
            }
        } else if (path.mClusterId == kClusterPowerSource && path.mAttributeId == kAttrBatPercentRemaining) {
            uint8_t v = 0;
            if (is_null) {
                n->batt_valid = false;
            } else if (data->Get(v) == CHIP_NO_ERROR) {
                n->batt = v;
                n->batt_valid = true;
            }
        } else {
            known = false;
        }
        if (known) {
            n->last_update_us = esp_timer_get_time();
            n->sub = SUB_ACTIVE;
        }
    }
    unlock();
}

void on_subscription_done(uint64_t node_id, uint32_t subscription_id)
{
    ESP_LOGW(TAG, "Subscription 0x%" PRIx32 " für 0x%" PRIX64 " beendet", subscription_id, node_id);
    lock();
    node_t *n = find_node_locked(node_id);
    if (n) {
        set_lost_locked(n);
        n->sub = SUB_IDLE;
        n->sub_cmd = nullptr;
        n->sub_since_us = esp_timer_get_time();
    }
    unlock();
}

void on_subscription_failure(void *cmd)
{
    lock();
    for (auto &n : s_nodes) {
        if (n.used && n.sub_cmd == cmd) {
            ESP_LOGW(TAG, "Sensor 0x%" PRIX64 " nicht erreichbar, neuer Versuch folgt", n.node_id);
            n.sub = SUB_IDLE;
            n.sub_cmd = nullptr;
            n.sub_since_us = esp_timer_get_time();
        }
    }
    unlock();
}

/* Läuft im CHIP-Task. */
void start_subscription(uint64_t node_id)
{
    ScopedMemoryBufferWithSize<AttributePathParams> attrs;
    ScopedMemoryBufferWithSize<chip::app::EventPathParams> events;
    attrs.Alloc(4);
    if (!attrs.Get()) {
        ESP_LOGE(TAG, "Kein Speicher für Attributpfade");
        return;
    }
    // Endpoint-Wildcard: TIMMERFLOTTE legt Temperatur und Feuchte auf eigene Endpoints.
    attrs[0] = AttributePathParams(chip::kInvalidEndpointId, kClusterTemperature, kAttrMeasuredValue);
    attrs[1] = AttributePathParams(chip::kInvalidEndpointId, kClusterHumidity, kAttrMeasuredValue);
    attrs[2] = AttributePathParams(chip::kInvalidEndpointId, kClusterPowerSource, kAttrBatPercentRemaining);
    attrs[3] = AttributePathParams(chip::kInvalidEndpointId, kClusterBooleanState, kAttrStateValue);

    subscribe_command *cmd = chip::Platform::New<subscribe_command>(
        node_id, std::move(attrs), std::move(events), 1, CONFIG_TF_SUB_MAX_INTERVAL, true, on_attribute, nullptr,
        on_subscription_done, on_subscription_failure);
    if (!cmd) {
        ESP_LOGE(TAG, "Kein Speicher für Subscription");
        return;
    }

    lock();
    node_t *n = find_node_locked(node_id);
    if (n) {
        set_lost_locked(n);
        n->sub = SUB_CONNECTING;
        n->sub_cmd = cmd;
        n->sub_since_us = esp_timer_get_time();
    }
    unlock();

    ESP_LOGI(TAG, "Subscription für Sensor 0x%" PRIX64 " wird aufgebaut", node_id);
    if (cmd->send_command() != ESP_OK) { // cmd wurde bereits freigegeben
        lock();
        n = find_node_locked(node_id);
        if (n) {
            n->sub = SUB_IDLE;
            n->sub_cmd = nullptr;
        }
        unlock();
    }
}

/* Läuft im CHIP-Task: Funkstärke der direkt verbundenen Sensoren aus der Thread-Tabelle übernehmen. */
void update_signal()
{
    auto *ctrl = matter_controller_client::get_instance().get_commissioner();
    if (!ctrl) {
        return;
    }
    uint64_t ids[TF_MAX_NODES];
    int n = 0;
    lock();
    for (auto &s : s_nodes) {
        if (s.used && s.sub == SUB_ACTIVE && !is_ble(s.node_id)) ids[n++] = s.node_id;
    }
    unlock();
    for (int i = 0; i < n; i++) {
        int8_t rssi = 0;
        uint8_t lqi = 0;
        chip::Transport::PeerAddress addr;
        if (ctrl->GetPeerAddress(ids[i], addr) == CHIP_NO_ERROR) {
            uint8_t ip[16];
            uint8_t *w = ip;
            addr.GetIPAddress().WriteAddress(w);
            thread_net_child_signal(ip, &rssi, &lqi);
        }
        lock();
        if (node_t *s = find_node_locked(ids[i])) {
            s->rssi = rssi;
            s->lqi = lqi;
        }
        unlock();
    }
}

/* Läuft im CHIP-Task: prüft Subscriptions und Pairing-Timeout. */
void watchdog_work(intptr_t)
{
    const int64_t now = esp_timer_get_time();
    uint64_t to_start[TF_MAX_NODES];
    bool restart[TF_MAX_NODES];
    int count = 0;

    lock();
    if (s_pair.state == PAIR_RUNNING && !s_pair.pase_ok && now - s_pair.started_us > 75 * kSecond) {
        s_pair.state = PAIR_FAILED;
        snprintf(s_pair.msg, sizeof(s_pair.msg),
                 "Sensor nicht gefunden. Pulsiert die weiße LED im Batteriefach? Sonst Systemtaste 10 s halten "
                 "(Werksreset) und direkt neben der Bridge erneut verbinden. Passt der Code zu diesem Sensor?");
    }
    if (s_pair.state == PAIR_RUNNING && now - s_pair.started_us > kPairingTimeout) {
        s_pair.state = PAIR_FAILED;
        snprintf(s_pair.msg, sizeof(s_pair.msg),
                 "Zeitüberschreitung. Ist der Sensor im Pairing-Modus und in Bluetooth-Reichweite?");
    }
    for (auto &n : s_nodes) {
        if (!n.used) {
            continue;
        }
        if (is_ble(n.node_id)) { // sendet von selbst, kein Abo: nur den Empfang überwachen
            if ((n.sub == SUB_ACTIVE && now - n.last_update_us > kBleOffline) ||
                (n.sub == SUB_CONNECTING && now - n.sub_since_us > kBleFirstWait)) {
                ESP_LOGW(TAG, "%s: per Bluetooth nicht mehr zu hören", n.name);
                n.lost_us = n.last_update_us ? n.last_update_us : n.sub_since_us;
                n.sub = SUB_IDLE;
            }
            continue;
        }
        bool start = false, rs = false;
        switch (n.sub) {
        case SUB_IDLE:
            start = (n.sub_since_us == 0) || (now - n.sub_since_us > kRetryIdle);
            break;
        case SUB_CONNECTING:
            start = rs = (now - n.sub_since_us > kConnectTimeout);
            break;
        case SUB_ACTIVE:
            start = rs = (n.last_update_us != 0 && now - n.last_update_us > stale_after_us(n));
            break;
        }
        if (start) {
            restart[count] = rs;
            to_start[count++] = n.node_id;
        }
    }
    unlock();

    update_signal();

    for (int i = 0; i < count; i++) {
        if (restart[i]) {
            ESP_LOGW(TAG, "Sensor 0x%" PRIX64 " meldet sich nicht, Subscription wird neu aufgebaut", to_start[i]);
            send_shutdown_subscriptions(to_start[i]);
        }
        start_subscription(to_start[i]);
    }
}

void watchdog_timer_cb(void *)
{
    chip::DeviceLayer::PlatformMgr().ScheduleWork(watchdog_work, 0);
}

/*
 * Tür-/Wassersensoren: jede Zustandsänderung als Ereignis im Flash (Bereich der
 * 5-Minuten-Werte, den diese Sensoren sonst nicht nutzen; ~3000 Ereignisse).
 * hour = Unix-Zeit in Sekunden, temp = Zustand (0/1), hum = Batterie in 0,01 %.
 */
void log_event_locked(node_t *n, bool state)
{
    const time_t wall = time(nullptr);
    if (n->type == TF_TYPE_CLIMATE || !time_valid(wall)) {
        return;
    }
    uint32_t t = static_cast<uint32_t>(wall);
    if (t <= n->ev_last) {
        t = n->ev_last + 1;
    }
    n->ev_last = t;
    hist_job_t j = {};
    j.fine = true;
    j.node_id = n->node_id;
    j.rec.hour = t;
    j.rec.temp = state ? 1 : 0;
    j.rec.hum = n->batt_valid ? static_cast<uint16_t>(n->batt * 50) : kInvalidHum;
    xQueueSend(s_hist_queue, &j, 0);
}

void history_timer_cb(void *)
{
    const int64_t now = esp_timer_get_time();
    const time_t wall = time(nullptr);
    const uint32_t cur_hour = time_valid(wall) ? static_cast<uint32_t>(wall / 3600) : 0;
    hist_job_t jobs[2 * TF_MAX_NODES];
    int njobs = 0;

    lock();
    for (auto &n : s_nodes) {
        if (!n.used) {
            continue;
        }
        const bool fresh = n.last_update_us != 0 && now - n.last_update_us < stale_after_us(n);
        n.hist_t[n.hist_head] = (fresh && n.temp_valid) ? n.temp : kInvalidTemp;
        n.hist_h[n.hist_head] = (fresh && n.hum_valid) ? n.hum : kInvalidHum;
        n.hist_head = (n.hist_head + 1) % TF_HISTORY_LEN;
        if (n.hist_count < TF_HISTORY_LEN) {
            n.hist_count++;
        }

        if (cur_hour == 0 || n.type != TF_TYPE_CLIMATE) {
            continue; // noch keine Uhrzeit bzw. kein Klimasensor
        }
        if (fresh && (n.temp_valid || n.hum_valid)) {
            hist_job_t &f = jobs[njobs++];
            f.forget = false;
            f.fine = true;
            f.node_id = n.node_id;
            f.rec.hour = static_cast<uint32_t>(wall / 300);
            f.rec.temp = n.temp_valid ? n.temp : kInvalidTemp;
            f.rec.hum = n.hum_valid ? n.hum : kInvalidHum;
        }
        if (n.acc_hour != cur_hour) {
            if (n.acc_hour != 0 && (n.acc_t_cnt || n.acc_h_cnt)) {
                hist_job_t &j = jobs[njobs++];
                j.forget = false;
                j.fine = false;
                j.node_id = n.node_id;
                j.rec.hour = n.acc_hour;
                j.rec.temp = n.acc_t_cnt ? static_cast<int16_t>(n.acc_t_sum / n.acc_t_cnt) : kInvalidTemp;
                j.rec.hum = n.acc_h_cnt ? static_cast<uint16_t>(n.acc_h_sum / n.acc_h_cnt) : kInvalidHum;
            }
            n.acc_hour = cur_hour;
            n.acc_t_sum = n.acc_h_sum = 0;
            n.acc_t_cnt = n.acc_h_cnt = 0;
        }
        if (fresh && n.temp_valid) {
            n.acc_t_sum += n.temp;
            n.acc_t_cnt++;
        }
        if (fresh && n.hum_valid) {
            n.acc_h_sum += n.hum;
            n.acc_h_cnt++;
        }
    }
    unlock();

    for (int i = 0; i < njobs; i++) {
        xQueueSend(s_hist_queue, &jobs[i], 0);
    }
}

/* --------------------------------------------------------------- Pairing */

void pair_fail_locked(const char *fmt, const char *detail)
{
    s_pair.state = PAIR_FAILED;
    snprintf(s_pair.msg, sizeof(s_pair.msg), fmt, detail);
    ESP_LOGE(TAG, "%s", s_pair.msg);
}

void on_pase(CHIP_ERROR err)
{
    lock();
    if (s_pair.state == PAIR_RUNNING) {
        if (err == CHIP_NO_ERROR) {
            s_pair.pase_ok = true;
            snprintf(s_pair.msg, sizeof(s_pair.msg), "Verbunden – Sensor wird ins Thread-Netz aufgenommen …");
        } else {
            pair_fail_locked("Bluetooth-Verbindung fehlgeschlagen (%s). Code richtig? Sensor im Pairing-Modus?",
                             err.AsString());
        }
    }
    unlock();
}

void on_commissioning_success(chip::ScopedNodeId peer)
{
    // esp-matter v1.4 vertauscht Node-ID und Fabric-Index im ScopedNodeId – daher die selbst
    // vergebene Node-ID aus dem laufenden Pairing verwenden.
    (void) peer;
    lock();
    const uint64_t node_id = s_pair.node_id;
    unlock();
    ESP_LOGI(TAG, "Sensor 0x%" PRIX64 " erfolgreich eingerichtet", node_id);
    lock();
    node_t *n = find_node_locked(node_id);
    if (!n) {
        for (auto &slot : s_nodes) {
            if (!slot.used) {
                memset(&slot, 0, sizeof(slot));
                slot.used = true;
                slot.node_id = node_id;
                n = &slot;
                break;
            }
        }
    }
    if (n) {
        copy_name(n->name, s_pair.name);
        n->lost_us = esp_timer_get_time();
        n->type = s_pair.type;
        n->sub = SUB_IDLE;
        n->sub_since_us = 0; // sofort abonnieren
        save_nodes_locked();
    }
    s_pair.state = PAIR_OK;
    snprintf(s_pair.msg, sizeof(s_pair.msg), "„%s“ ist eingerichtet. Erste Messwerte folgen gleich.", s_pair.name);
    unlock();
    chip::DeviceLayer::PlatformMgr().ScheduleWork(watchdog_work, 0);
}

void on_commissioning_failure(chip::ScopedNodeId peer, CHIP_ERROR err, chip::Controller::CommissioningStage stage,
                              std::optional<chip::Credentials::AttestationVerificationResult> attestation)
{
    lock();
    if (s_pair.cancelled) {
        unlock();
        return;
    }
    s_pair.state = PAIR_FAILED;
    if (attestation.has_value() &&
        attestation.value() != chip::Credentials::AttestationVerificationResult::kSuccess) {
        snprintf(s_pair.msg, sizeof(s_pair.msg),
                 "Geräte-Attestierung fehlgeschlagen (Code %d). PAA-Zertifikate mit tools/fetch_paa.py laden und "
                 "neu flashen.",
                 static_cast<int>(attestation.value()));
    } else {
        snprintf(s_pair.msg, sizeof(s_pair.msg), "Einrichtung fehlgeschlagen in Schritt %d: %s",
                 static_cast<int>(stage), err.AsString());
    }
    ESP_LOGE(TAG, "%s", s_pair.msg);
    unlock();
}

/* Läuft im CHIP-Task. */
void pair_work(intptr_t)
{
    static uint8_t s_dataset[254];
    size_t len = sizeof(s_dataset);
    char code[sizeof(s_pair.code)];
    uint64_t node_id;

    lock();
    memcpy(code, s_pair.code, sizeof(code));
    node_id = s_pair.node_id;
    unlock();

    if (!thread_net_get_active_tlvs(s_dataset, &len)) {
        lock();
        pair_fail_locked("%s", "Thread-Netz ist noch nicht bereit. Bitte kurz warten und erneut versuchen.");
        unlock();
        return;
    }
    ble_sensors_yield(); // Matter braucht Bluetooth jetzt selbst
    ESP_LOGI(TAG, "Starte Pairing für Node 0x%" PRIX64, node_id);
    if (pairing_code_thread(node_id, code, s_dataset, static_cast<uint8_t>(len)) != ESP_OK) {
        lock();
        pair_fail_locked("%s", "Pairing konnte nicht gestartet werden.");
        unlock();
    }
}

/* Entfernt Leer-/Trennzeichen aus manuellen Codes; QR-Inhalte ("MT:...") bleiben unverändert. */
bool normalize_code(const char *in, char *out, size_t out_len)
{
    while (*in == ' ') {
        in++;
    }
    if (strncasecmp(in, "MT:", 3) == 0) {
        size_t l = strlen(in);
        while (l > 0 && in[l - 1] == ' ') {
            l--;
        }
        if (l >= out_len) {
            return false;
        }
        memcpy(out, in, l);
        out[l] = 0;
        out[0] = 'M';
        out[1] = 'T';
        return true;
    }
    size_t o = 0;
    for (; *in; in++) {
        if (isdigit(static_cast<unsigned char>(*in))) {
            if (o + 1 >= out_len) {
                return false;
            }
            out[o++] = *in;
        } else if (*in != ' ' && *in != '-') {
            return false;
        }
    }
    out[o] = 0;
    return o == 11 || o == 21;
}

void remove_work(intptr_t arg)
{
    send_shutdown_subscriptions(static_cast<uint64_t>(static_cast<uint32_t>(arg)));
}

cJSON *add_nullable_number(cJSON *obj, const char *key, bool valid, double value)
{
    return valid ? cJSON_AddNumberToObject(obj, key, value) : cJSON_AddNullToObject(obj, key);
}

} // namespace

/* ================================================================ API */

void sensors_init()
{
    s_mtx = xSemaphoreCreateMutex();
    memset(s_nodes, 0, sizeof(s_nodes));
    history_store_init();
    s_hist_queue = xQueueCreate(16, sizeof(hist_job_t));
    xTaskCreate(history_writer_task, "tf_history", 4096, nullptr, 2, nullptr);
    memset(&s_pair, 0, sizeof(s_pair));
    load_nodes();

    pairing_command_callbacks_t callbacks;
    callbacks.pase_callback = on_pase;
    callbacks.commissioning_success_callback = on_commissioning_success;
    callbacks.commissioning_failure_callback = on_commissioning_failure;
    pairing_command::get_instance().set_callbacks(callbacks);

    esp_timer_create_args_t wd = {};
    wd.callback = watchdog_timer_cb;
    wd.name = "tf_watchdog";
    esp_timer_create(&wd, &s_watchdog_timer);
    esp_timer_start_periodic(s_watchdog_timer, 30 * kSecond);

    esp_timer_create_args_t hist = {};
    hist.callback = history_timer_cb;
    hist.name = "tf_history";
    esp_timer_create(&hist, &s_history_timer);
    esp_timer_start_periodic(s_history_timer, static_cast<uint64_t>(CONFIG_TF_HISTORY_INTERVAL) * kSecond);
}

esp_err_t sensors_pair(const char *setup_code, const char *name, uint8_t type, char *err_msg, size_t err_len)
{
    char code[sizeof(s_pair.code)];
    if (!setup_code || !normalize_code(setup_code, code, sizeof(code))) {
        snprintf(err_msg, err_len, "Ungültiger Code. Erwartet: 11-stelliger Zahlencode oder QR-Inhalt „MT:…“.");
        return ESP_ERR_INVALID_ARG;
    }

    lock();
    if (s_pair.state == PAIR_RUNNING) {
        unlock();
        snprintf(err_msg, err_len, "Es läuft bereits ein Pairing.");
        return ESP_ERR_INVALID_STATE;
    }
    int used = 0;
    for (auto &n : s_nodes) {
        used += n.used ? 1 : 0;
    }
    if (used >= TF_MAX_NODES) {
        unlock();
        snprintf(err_msg, err_len, "Maximal %d Sensoren möglich.", TF_MAX_NODES);
        return ESP_ERR_NO_MEM;
    }
    memset(&s_pair, 0, sizeof(s_pair));
    s_pair.state = PAIR_RUNNING;
    s_pair.type = type <= TF_TYPE_LEAK ? type : static_cast<uint8_t>(TF_TYPE_CLIMATE);
    strncpy(s_pair.code, code, sizeof(s_pair.code) - 1);
    if (name && name[0]) {
        copy_name(s_pair.name, name);
    } else {
        snprintf(s_pair.name, TF_NAME_LEN, "Sensor %d", used + 1);
    }
    s_pair.node_id = s_next_node_id++;
    s_pair.started_us = esp_timer_get_time();
    snprintf(s_pair.msg, sizeof(s_pair.msg), "Suche Sensor per Bluetooth …");
    save_nodes_locked(); // next_id sichern
    unlock();

    chip::DeviceLayer::PlatformMgr().ScheduleWork(pair_work, 0);
    return ESP_OK;
}

namespace {
void cancel_work(intptr_t arg)
{
    const uint64_t node_id = static_cast<uint64_t>(static_cast<uint32_t>(arg));
    CHIP_ERROR err = matter_controller_client::get_instance().get_commissioner()->StopPairing(node_id);
    ESP_LOGW(TAG, "Pairing für 0x%" PRIX64 " abgebrochen (%s)", node_id, err.AsString());
}
} // namespace

esp_err_t sensors_pair_cancel()
{
    lock();
    if (s_pair.state != PAIR_RUNNING) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_pair.cancelled = true;
    s_pair.state = PAIR_FAILED;
    snprintf(s_pair.msg, sizeof(s_pair.msg), "Abgebrochen.");
    const uint64_t node_id = s_pair.node_id;
    unlock();
    chip::DeviceLayer::PlatformMgr().ScheduleWork(cancel_work, static_cast<intptr_t>(static_cast<uint32_t>(node_id)));
    return ESP_OK;
}

esp_err_t sensors_rename(uint64_t node_id, const char *name)
{
    if (!name || !name[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    node_t *n = find_node_locked(node_id);
    if (n) {
        copy_name(n->name, name);
        save_nodes_locked();
    }
    unlock();
    return n ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t sensors_remove(uint64_t node_id)
{
    lock();
    node_t *n = find_node_locked(node_id);
    if (n) {
        n->used = false;
        save_nodes_locked();
    }
    unlock();
    if (!n) {
        return ESP_ERR_NOT_FOUND;
    }
    hist_job_t job = {};
    job.forget = true;
    job.node_id = node_id;
    xQueueSend(s_hist_queue, &job, 0);
    if (is_ble(node_id)) {
        return ESP_OK; // keine Matter-Verbindung vorhanden
    }
    // Eigene Node-IDs beginnen bei 0x1001 und passen in 32 Bit.
    chip::DeviceLayer::PlatformMgr().ScheduleWork(remove_work, static_cast<intptr_t>(static_cast<uint32_t>(node_id)));
    return ESP_OK;
}

esp_err_t sensors_set_outdoor(uint64_t node_id, bool outdoor)
{
    lock();
    node_t *n = find_node_locked(node_id);
    if (n && n->type != TF_TYPE_CLIMATE) {
        n = nullptr;
    }
    if (n && n->outdoor != outdoor) {
        n->outdoor = outdoor;
        save_nodes_locked();
    }
    unlock();
    return n ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/* ------------------------------------------------- Bluetooth-Sensoren */

esp_err_t sensors_ble_add(uint64_t mac, const char *name, bool outdoor, char *err_msg, size_t err_len)
{
    const uint64_t id = kBlePrefix | mac;
    lock();
    node_t *slot = nullptr;
    int used = 0;
    for (auto &n : s_nodes) {
        if (n.used) {
            used++;
        } else if (!slot) {
            slot = &n;
        }
    }
    if (find_node_locked(id)) {
        unlock();
        snprintf(err_msg, err_len, "Dieser Sensor ist schon eingetragen.");
        return ESP_ERR_INVALID_STATE;
    }
    if (!slot || (s_pair.state == PAIR_RUNNING && used + 1 >= TF_MAX_NODES)) {
        unlock();
        snprintf(err_msg, err_len, "Maximal %d Sensoren möglich.", TF_MAX_NODES);
        return ESP_ERR_NO_MEM;
    }
    memset(slot, 0, sizeof(*slot));
    slot->node_id = id;
    slot->type = TF_TYPE_CLIMATE;
    slot->outdoor = outdoor;
    slot->sub = SUB_CONNECTING;
    slot->sub_since_us = slot->lost_us = esp_timer_get_time();
    if (name && name[0]) {
        copy_name(slot->name, name);
    } else {
        copy_name(slot->name, outdoor ? "Außen" : "SwitchBot");
    }
    slot->used = true;
    save_nodes_locked();
    unlock();
    return ESP_OK;
}

bool sensors_ble_known(uint64_t mac)
{
    lock();
    const bool known = find_node_locked(kBlePrefix | mac) != nullptr;
    unlock();
    return known;
}

void sensors_ble_report(uint64_t mac, bool has_values, int16_t temp, uint16_t hum, int8_t battery, int8_t rssi)
{
    const int64_t now = esp_timer_get_time();
    lock();
    node_t *n = find_node_locked(kBlePrefix | mac);
    if (n) {
        if (battery >= 0) {
            n->batt = static_cast<uint8_t>(battery * 2);
            n->batt_valid = true;
            n->batt_us = now;
        }
        if (rssi != 0) {
            // glätten, einzelne Pakete schwanken stark
            n->rssi = n->rssi && n->sub == SUB_ACTIVE ? static_cast<int8_t>((3 * n->rssi + rssi) / 4) : rssi;
        }
        if (has_values) {
            n->temp = temp;
            n->hum = hum;
            n->temp_valid = n->hum_valid = true;
            n->last_update_us = now;
            n->sub = SUB_ACTIVE;
        }
    }
    unlock();
}

void sensors_ble_pending(int64_t since_us, int *total, int *missing, int *no_battery)
{
    const int64_t now = esp_timer_get_time();
    *total = *missing = *no_battery = 0;
    lock();
    for (auto &n : s_nodes) {
        if (!n.used || !is_ble(n.node_id)) {
            continue;
        }
        (*total)++;
        *missing += n.last_update_us < since_us ? 1 : 0;
        *no_battery += (n.batt_us == 0 || now - n.batt_us > 3600 * kSecond) ? 1 : 0;
    }
    unlock();
}

bool sensors_pairing_busy()
{
    lock();
    const bool busy = s_pair.state == PAIR_RUNNING;
    unlock();
    return busy;
}

char *sensors_state_json()
{
    thread_net_info_t thread;
    thread_net_get_info(&thread);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(esp_timer_get_time() / kSecond));

    cJSON *th = cJSON_AddObjectToObject(root, "thread");
    cJSON_AddBoolToObject(th, "ready", thread.ready);
    cJSON_AddStringToObject(th, "role", thread.role);
    cJSON_AddStringToObject(th, "name", thread.network_name);
    cJSON_AddNumberToObject(th, "channel", thread.channel);
    char pan[8];
    snprintf(pan, sizeof(pan), "0x%04X", thread.pan_id);
    cJSON_AddStringToObject(th, "panid", pan);

    const int64_t now = esp_timer_get_time();
    lock();
    cJSON *pr = cJSON_AddObjectToObject(root, "pairing");
    static const char *kPairStates[] = {"idle", "running", "ok", "failed"};
    cJSON_AddStringToObject(pr, "state", kPairStates[s_pair.state]);
    cJSON_AddStringToObject(pr, "msg", s_pair.msg);

    cJSON *arr = cJSON_AddArrayToObject(root, "sensors");
    for (auto &n : s_nodes) {
        if (!n.used) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        char id[20];
        snprintf(id, sizeof(id), "%" PRIX64, n.node_id);
        cJSON_AddStringToObject(o, "id", id);
        cJSON_AddStringToObject(o, "name", n.name);
        cJSON_AddStringToObject(o, "radio", is_ble(n.node_id) ? "ble" : "thread");
        cJSON_AddBoolToObject(o, "outdoor", n.outdoor);
        add_nullable_number(o, "temp", n.temp_valid, n.temp / 100.0);
        add_nullable_number(o, "hum", n.hum_valid, n.hum / 100.0);
        add_nullable_number(o, "battery", n.batt_valid, n.batt / 2.0);
        add_nullable_number(o, "age_s", n.last_update_us != 0,
                            static_cast<double>((now - n.last_update_us) / kSecond));
        add_nullable_number(o, "rssi", n.rssi != 0 && n.sub == SUB_ACTIVE, n.rssi);
        const char *status = "offline";
        if (n.sub == SUB_ACTIVE && now - n.last_update_us < stale_after_us(n)) {
            status = "active";
        } else if (n.sub == SUB_CONNECTING) {
            status = "connecting";
        }
        cJSON_AddStringToObject(o, "status", status);
        static const char *kTypes[] = {"climate", "contact", "leak"};
        cJSON_AddStringToObject(o, "type", kTypes[n.type <= TF_TYPE_LEAK ? n.type : 0]);
        if (n.bool_valid) {
            cJSON_AddBoolToObject(o, "state", n.bool_state);
            cJSON_AddNumberToObject(o, "state_age_s", static_cast<double>((now - n.bool_change_us) / kSecond));
        } else {
            cJSON_AddNullToObject(o, "state");
        }
        cJSON_AddItemToArray(arr, o);
    }
    unlock();

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

namespace {

struct bucket_ctx_t {
    uint32_t start_hour, bucket_hours, n;
    int32_t *t_sum, *h_sum;
    uint16_t *t_cnt, *h_cnt;
};

void bucket_cb(const hist_rec_t *r, void *p)
{
    auto *c = static_cast<bucket_ctx_t *>(p);
    if (r->hour < c->start_hour) {
        return;
    }
    const uint32_t idx = (r->hour - c->start_hour) / c->bucket_hours;
    if (idx >= c->n) {
        return;
    }
    if (r->temp != kInvalidTemp) {
        c->t_sum[idx] += r->temp;
        c->t_cnt[idx]++;
    }
    if (r->hum != kInvalidHum) {
        c->h_sum[idx] += r->hum;
        c->h_cnt[idx]++;
    }
}

} // namespace

namespace {
struct ev_ctx_t {
    uint32_t *t;
    uint8_t *s;
    int n, max;
};

void ev_cb(const hist_rec_t *r, void *ctx)
{
    auto *c = static_cast<ev_ctx_t *>(ctx);
    if (r->hour < 1600000000u || c->n >= c->max) {
        return; // keine Ereignis-Zeit (ältere Daten)
    }
    c->t[c->n] = r->hour;
    c->s[c->n] = r->temp ? 1 : 0;
    c->n++;
}
} // namespace

char *sensors_events_json(uint64_t node_id)
{
    lock();
    node_t *n = find_node_locked(node_id);
    const bool known = n != nullptr;
    const uint8_t type = n ? n->type : 0;
    unlock();
    if (!known) {
        return nullptr;
    }
    ev_ctx_t c = {};
    c.max = 4200;
    c.t = static_cast<uint32_t *>(calloc(c.max, sizeof(uint32_t)));
    c.s = static_cast<uint8_t *>(calloc(c.max, 1));
    if (!c.t || !c.s) {
        free(c.t);
        free(c.s);
        return nullptr;
    }
    if (type != TF_TYPE_CLIMATE) {
        history_store_foreach_fine(node_id, ev_cb, &c);
    }
    // nach Zeit sortieren (Ringpuffer ist ab der Schreibposition gedreht)
    int *idx = static_cast<int *>(malloc(sizeof(int) * (c.n ? c.n : 1)));
    for (int i = 0; i < c.n; i++) idx[i] = i;
    std::sort(idx, idx + c.n, [&](int a, int b) { return c.t[a] < c.t[b]; });
    // als kompakter Text: {"events":[[t,s],...]}
    const size_t cap = 32 + static_cast<size_t>(c.n) * 16;
    char *out = static_cast<char *>(malloc(cap));
    if (out) {
        size_t o = snprintf(out, cap, "{\"events\":[");
        for (int i = 0; i < c.n; i++) {
            o += snprintf(out + o, cap - o, "%s[%" PRIu32 ",%u]", i ? "," : "", c.t[idx[i]], c.s[idx[i]]);
        }
        snprintf(out + o, cap - o, "]}");
    }
    free(idx);
    free(c.t);
    free(c.s);
    return out;
}

char *sensors_history_json(uint64_t node_id, const char *range)
{
    lock();
    const bool known = find_node_locked(node_id) != nullptr;
    unlock();
    if (!known) {
        return nullptr;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *t = cJSON_AddArrayToObject(root, "t");
    cJSON *h = cJSON_AddArrayToObject(root, "h");
    const time_t wall = time(nullptr);

    if ((!range || strcmp(range, "day") == 0) && time_valid(wall)) {
        // 24 h im 5-Minuten-Raster aus dem Flash (übersteht Neustarts und Updates)
        const uint32_t n = 288;
        const uint32_t cur = static_cast<uint32_t>(wall / 300);
        bucket_ctx_t c = {};
        c.n = n;
        c.bucket_hours = 1; // hier: 1 Bucket = 5 Minuten
        c.start_hour = cur - n + 1;
        c.t_sum = static_cast<int32_t *>(calloc(n, sizeof(int32_t)));
        c.h_sum = static_cast<int32_t *>(calloc(n, sizeof(int32_t)));
        c.t_cnt = static_cast<uint16_t *>(calloc(n, sizeof(uint16_t)));
        c.h_cnt = static_cast<uint16_t *>(calloc(n, sizeof(uint16_t)));
        if (c.t_sum && c.h_sum && c.t_cnt && c.h_cnt) {
            history_store_foreach_fine(node_id, bucket_cb, &c);
            // vorne leere Werte abschneiden (Sensor neu / Verlauf jünger als 24 h)
            uint32_t first = 0;
            while (first < n && !c.t_cnt[first] && !c.h_cnt[first]) {
                first++;
            }
            for (uint32_t i = first; i < n; i++) {
                cJSON_AddItemToArray(t, c.t_cnt[i] ? cJSON_CreateNumber(c.t_sum[i] / c.t_cnt[i] / 100.0)
                                                   : cJSON_CreateNull());
                cJSON_AddItemToArray(h, c.h_cnt[i] ? cJSON_CreateNumber(c.h_sum[i] / c.h_cnt[i] / 100.0)
                                                   : cJSON_CreateNull());
            }
            cJSON_AddNumberToObject(root, "start", (c.start_hour + first) * 300.0);
        }
        free(c.t_sum);
        free(c.h_sum);
        free(c.t_cnt);
        free(c.h_cnt);
        cJSON_AddNumberToObject(root, "interval_s", 300);
    } else if (!range || strcmp(range, "day") == 0) {
        // 24 h aus dem RAM (5-Minuten-Raster)
        cJSON_AddNumberToObject(root, "interval_s", CONFIG_TF_HISTORY_INTERVAL);
        lock();
        node_t *n = find_node_locked(node_id);
        uint16_t count = n ? n->hist_count : 0;
        if (n) {
            const uint16_t start = (n->hist_head + TF_HISTORY_LEN - n->hist_count) % TF_HISTORY_LEN;
            for (uint16_t i = 0; i < n->hist_count; i++) {
                const uint16_t idx = (start + i) % TF_HISTORY_LEN;
                cJSON_AddItemToArray(t, n->hist_t[idx] == kInvalidTemp ? cJSON_CreateNull()
                                                                        : cJSON_CreateNumber(n->hist_t[idx] / 100.0));
                cJSON_AddItemToArray(h, n->hist_h[idx] == kInvalidHum ? cJSON_CreateNull()
                                                                       : cJSON_CreateNumber(n->hist_h[idx] / 100.0));
            }
        }
        unlock();
        if (time_valid(wall)) {
            cJSON_AddNumberToObject(root, "start",
                                    static_cast<double>(wall - static_cast<time_t>(count) * CONFIG_TF_HISTORY_INTERVAL));
        }
    } else {
        // Woche/Monat: Stundenwerte, Jahr: Tageswerte – aus dem Flash
        uint32_t n = 168, bucket = 1;
        if (strcmp(range, "month") == 0) {
            n = 720;
        } else if (strcmp(range, "year") == 0) {
            n = 366;
            bucket = 24;
        }
        if (!time_valid(wall)) {
            cJSON_Delete(root);
            return strdup("{\"error\":\"Uhrzeit noch nicht synchronisiert\",\"t\":[],\"h\":[]}");
        }
        const uint32_t cur = static_cast<uint32_t>(wall / 3600);
        bucket_ctx_t c = {};
        c.n = n;
        c.bucket_hours = bucket;
        c.start_hour = (cur / bucket - n + 1) * bucket;
        c.t_sum = static_cast<int32_t *>(calloc(n, sizeof(int32_t)));
        c.h_sum = static_cast<int32_t *>(calloc(n, sizeof(int32_t)));
        c.t_cnt = static_cast<uint16_t *>(calloc(n, sizeof(uint16_t)));
        c.h_cnt = static_cast<uint16_t *>(calloc(n, sizeof(uint16_t)));
        if (c.t_sum && c.h_sum && c.t_cnt && c.h_cnt) {
            history_store_foreach(node_id, bucket_cb, &c);
            for (uint32_t i = 0; i < n; i++) {
                cJSON_AddItemToArray(t, c.t_cnt[i] ? cJSON_CreateNumber(c.t_sum[i] / c.t_cnt[i] / 100.0)
                                                   : cJSON_CreateNull());
                cJSON_AddItemToArray(h, c.h_cnt[i] ? cJSON_CreateNumber(c.h_sum[i] / c.h_cnt[i] / 100.0)
                                                   : cJSON_CreateNull());
            }
        }
        free(c.t_sum);
        free(c.h_sum);
        free(c.t_cnt);
        free(c.h_cnt);
        cJSON_AddNumberToObject(root, "interval_s", bucket * 3600.0);
        cJSON_AddNumberToObject(root, "start", c.start_hour * 3600.0);
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

int sensors_snapshot(tf_snapshot_t *out, int max)
{
    const int64_t now = esp_timer_get_time();
    int count = 0;
    lock();
    for (auto &n : s_nodes) {
        if (!n.used || count >= max) {
            continue;
        }
        tf_snapshot_t &o = out[count++];
        memset(&o, 0, sizeof(o));
        o.node_id = n.node_id;
        memcpy(o.name, n.name, TF_NAME_LEN);
        const bool fresh = n.last_update_us != 0 && now - n.last_update_us < stale_after_us(n);
        o.temp_valid = fresh && n.temp_valid;
        o.hum_valid = fresh && n.hum_valid;
        o.batt_valid = n.batt_valid;
        o.temp = n.temp / 100.0f;
        o.hum = n.hum / 100.0f;
        o.battery = n.batt / 2.0f;
        o.age_s = n.last_update_us ? (now - n.last_update_us) / kSecond : -1;
        o.offline_s = n.sub == SUB_ACTIVE ? 0 : (now - n.lost_us) / kSecond;
        o.type = n.type;
        o.outdoor = n.outdoor;
        o.bool_valid = n.bool_valid;
        o.bool_state = n.bool_state;
        o.bool_age_s = n.bool_valid ? (now - n.bool_change_us) / kSecond : -1;
    }
    unlock();
    return count;
}

bool sensors_get_name(uint64_t node_id, char *name, size_t len)
{
    lock();
    node_t *n = find_node_locked(node_id);
    if (n) {
        strlcpy(name, n->name, len);
    }
    unlock();
    return n != nullptr;
}
