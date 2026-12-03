/*
 * Layout der Partition "history":
 *   0x00000           Header (4 KB): Magic, Version, Node-ID je Slot
 *   0x01000 + n*128K  Slot n (n = 0..7): 16384 Datensätze à 8 Byte, Ring
 *
 * Vor dem Beschreiben eines neuen 4-KB-Sektors wird dieser gelöscht – dabei gehen die
 * ältesten 512 Stunden verloren, es bleiben aber immer mehr als 1,8 Jahre erhalten.
 */
#include "history_store.h"
#include "sensor_manager.h"

#include <string.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "history";

namespace {

constexpr uint32_t kMagic = 0x53484654; // "TFHS"
constexpr uint32_t kVersion = 1;
constexpr size_t kSector = 4096;
constexpr size_t kHeaderSize = kSector;
constexpr size_t kSlotSize = 128 * 1024;
constexpr uint32_t kRecs = kSlotSize / sizeof(hist_rec_t);
constexpr uint32_t kRecsPerSector = kSector / sizeof(hist_rec_t);
constexpr int kSlots = TF_MAX_NODES;
constexpr uint32_t kEmpty = 0xFFFFFFFF;

struct header_t {
    uint32_t magic;
    uint32_t version;
    uint64_t nodes[kSlots]; // 0 = frei
};

static_assert(sizeof(hist_rec_t) == 8, "Datensatz muss 8 Byte groß sein");

const esp_partition_t *s_part;
SemaphoreHandle_t s_mtx;
header_t s_hdr;
uint32_t s_next[kSlots];
uint32_t s_last_hour[kSlots];
hist_rec_t *s_buf; // ein Sektor Lesepuffer

size_t slot_offset(int slot) { return kHeaderSize + static_cast<size_t>(slot) * kSlotSize; }

esp_err_t write_header()
{
    esp_err_t err = esp_partition_erase_range(s_part, 0, kSector);
    if (err == ESP_OK) {
        err = esp_partition_write(s_part, 0, &s_hdr, sizeof(s_hdr));
    }
    return err;
}

int find_slot(uint64_t node_id)
{
    for (int i = 0; i < kSlots; i++) {
        if (s_hdr.nodes[i] == node_id) {
            return i;
        }
    }
    return -1;
}

/* Sucht im Ring den neuesten Datensatz und setzt die Schreibposition dahinter. */
void scan_slot(int slot)
{
    uint32_t best_hour = 0, best_idx = kEmpty;
    for (uint32_t sec = 0; sec < kRecs / kRecsPerSector; sec++) {
        if (esp_partition_read(s_part, slot_offset(slot) + sec * kSector, s_buf, kSector) != ESP_OK) {
            continue;
        }
        for (uint32_t i = 0; i < kRecsPerSector; i++) {
            const uint32_t h = s_buf[i].hour;
            if (h != kEmpty && (best_idx == kEmpty || h > best_hour)) {
                best_hour = h;
                best_idx = sec * kRecsPerSector + i;
            }
        }
    }
    s_next[slot] = best_idx == kEmpty ? 0 : (best_idx + 1) % kRecs;
    s_last_hour[slot] = best_idx == kEmpty ? 0 : best_hour;
}

} // namespace

esp_err_t history_store_init()
{
    s_mtx = xSemaphoreCreateMutex();
    s_buf = static_cast<hist_rec_t *>(heap_caps_malloc(kSector, MALLOC_CAP_DEFAULT));
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "history");
    if (!s_part || !s_buf) {
        ESP_LOGE(TAG, "Partition 'history' fehlt – Langzeitverlauf deaktiviert");
        s_part = nullptr;
        return ESP_ERR_NOT_FOUND;
    }
    if (s_part->size < kHeaderSize + kSlots * kSlotSize) {
        ESP_LOGE(TAG, "Partition 'history' zu klein");
        s_part = nullptr;
        return ESP_ERR_INVALID_SIZE;
    }

    esp_partition_read(s_part, 0, &s_hdr, sizeof(s_hdr));
    if (s_hdr.magic != kMagic || s_hdr.version != kVersion) {
        ESP_LOGW(TAG, "Langzeitspeicher wird eingerichtet");
        // Slots werden erst beim Belegen gelöscht
        memset(&s_hdr, 0, sizeof(s_hdr));
        s_hdr.magic = kMagic;
        s_hdr.version = kVersion;
        write_header();
    }
    for (int i = 0; i < kSlots; i++) {
        s_next[i] = 0;
        s_last_hour[i] = 0;
        if (s_hdr.nodes[i] != 0) {
            scan_slot(i);
        }
    }
    ESP_LOGI(TAG, "Langzeitspeicher bereit");
    return ESP_OK;
}

esp_err_t history_store_append(uint64_t node_id, const hist_rec_t *rec)
{
    if (!s_part) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    int slot = find_slot(node_id);
    if (slot < 0) {
        slot = find_slot(0);
        if (slot >= 0) {
            // Slot frisch belegen: alte Daten eines früheren Sensors löschen
            err = esp_partition_erase_range(s_part, slot_offset(slot), kSlotSize);
            s_hdr.nodes[slot] = node_id;
            if (err == ESP_OK) {
                err = write_header();
            }
            s_next[slot] = 0;
            s_last_hour[slot] = 0;
        } else {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err == ESP_OK && rec->hour > s_last_hour[slot]) {
        const uint32_t pos = s_next[slot];
        const size_t off = slot_offset(slot) + pos * sizeof(hist_rec_t);
        if (pos % kRecsPerSector == 0) {
            err = esp_partition_erase_range(s_part, off, kSector);
        }
        if (err == ESP_OK) {
            err = esp_partition_write(s_part, off, rec, sizeof(*rec));
        }
        if (err == ESP_OK) {
            s_next[slot] = (pos + 1) % kRecs;
            s_last_hour[slot] = rec->hour;
        }
    }
    xSemaphoreGive(s_mtx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Schreiben fehlgeschlagen: %s", esp_err_to_name(err));
    }
    return err;
}

void history_store_forget(uint64_t node_id)
{
    if (!s_part) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const int slot = find_slot(node_id);
    if (slot >= 0) {
        s_hdr.nodes[slot] = 0;
        write_header();
    }
    xSemaphoreGive(s_mtx);
}

esp_err_t history_store_foreach(uint64_t node_id, hist_cb_t cb, void *ctx)
{
    if (!s_part) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const int slot = find_slot(node_id);
    if (slot >= 0) {
        for (uint32_t sec = 0; sec < kRecs / kRecsPerSector; sec++) {
            if (esp_partition_read(s_part, slot_offset(slot) + sec * kSector, s_buf, kSector) != ESP_OK) {
                continue;
            }
            for (uint32_t i = 0; i < kRecsPerSector; i++) {
                if (s_buf[i].hour != kEmpty) {
                    cb(&s_buf[i], ctx);
                }
            }
        }
    }
    xSemaphoreGive(s_mtx);
    return slot >= 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}
