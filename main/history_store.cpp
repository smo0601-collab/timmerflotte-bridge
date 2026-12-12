/*
 * Layout der Partition "history" (Version 2):
 *   0x00000           Header (4 KB): Magic, Version, Node-ID je Slot
 *   0x01000 + n*128K  Slot n (n = 0..7):
 *                       96 KB Stundenwerte   (12288 Datensätze ≈ 1,4 Jahre)
 *                       32 KB 5-Minuten-Werte ( 4096 Datensätze ≈ 14 Tage)
 *
 * Beide Bereiche sind Ringpuffer. Vor dem Beschreiben eines neuen 4-KB-Sektors wird dieser
 * gelöscht – dabei gehen jeweils die ältesten 512 Datensätze verloren.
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
constexpr uint32_t kVersion = 2;
constexpr size_t kSector = 4096;
constexpr size_t kHeaderSize = kSector;
constexpr size_t kSlotSize = 128 * 1024;
constexpr int kSlots = TF_MAX_NODES;
constexpr uint32_t kEmpty = 0xFFFFFFFF;
constexpr uint32_t kRecsPerSector = kSector / sizeof(hist_rec_t);

struct region_t {
    size_t offset; // innerhalb des Slots
    uint32_t recs;
};
// 0 = Stundenwerte, 1 = 5-Minuten-Werte
constexpr region_t kRegions[2] = {{0, (96 * 1024) / sizeof(hist_rec_t)}, {96 * 1024, (32 * 1024) / sizeof(hist_rec_t)}};

struct header_t {
    uint32_t magic;
    uint32_t version;
    uint64_t nodes[kSlots]; // 0 = frei
};

static_assert(sizeof(hist_rec_t) == 8, "Datensatz muss 8 Byte groß sein");

const esp_partition_t *s_part;
SemaphoreHandle_t s_mtx;
header_t s_hdr;
uint32_t s_next[kSlots][2];
uint32_t s_last[kSlots][2];
hist_rec_t *s_buf; // ein Sektor Lesepuffer

size_t region_offset(int slot, int region)
{
    return kHeaderSize + static_cast<size_t>(slot) * kSlotSize + kRegions[region].offset;
}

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
void scan_region(int slot, int region)
{
    uint32_t best = 0, best_idx = kEmpty;
    const uint32_t sectors = kRegions[region].recs / kRecsPerSector;
    for (uint32_t sec = 0; sec < sectors; sec++) {
        if (esp_partition_read(s_part, region_offset(slot, region) + sec * kSector, s_buf, kSector) != ESP_OK) {
            continue;
        }
        for (uint32_t i = 0; i < kRecsPerSector; i++) {
            const uint32_t h = s_buf[i].hour;
            if (h != kEmpty && (best_idx == kEmpty || h > best)) {
                best = h;
                best_idx = sec * kRecsPerSector + i;
            }
        }
    }
    s_next[slot][region] = best_idx == kEmpty ? 0 : (best_idx + 1) % kRegions[region].recs;
    s_last[slot][region] = best_idx == kEmpty ? 0 : best;
}

esp_err_t append(int region, uint64_t node_id, const hist_rec_t *rec)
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
            err = esp_partition_erase_range(s_part, region_offset(slot, 0), kSlotSize);
            s_hdr.nodes[slot] = node_id;
            if (err == ESP_OK) {
                err = write_header();
            }
            memset(s_next[slot], 0, sizeof(s_next[slot]));
            memset(s_last[slot], 0, sizeof(s_last[slot]));
        } else {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err == ESP_OK && rec->hour > s_last[slot][region]) {
        const uint32_t pos = s_next[slot][region];
        const size_t off = region_offset(slot, region) + pos * sizeof(hist_rec_t);
        if (pos % kRecsPerSector == 0) {
            err = esp_partition_erase_range(s_part, off, kSector);
        }
        if (err == ESP_OK) {
            err = esp_partition_write(s_part, off, rec, sizeof(*rec));
        }
        if (err == ESP_OK) {
            s_next[slot][region] = (pos + 1) % kRegions[region].recs;
            s_last[slot][region] = rec->hour;
        }
    }
    xSemaphoreGive(s_mtx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Schreiben fehlgeschlagen: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t foreach_region(int region, uint64_t node_id, hist_cb_t cb, void *ctx)
{
    if (!s_part) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const int slot = find_slot(node_id);
    if (slot >= 0) {
        const uint32_t sectors = kRegions[region].recs / kRecsPerSector;
        for (uint32_t sec = 0; sec < sectors; sec++) {
            if (esp_partition_read(s_part, region_offset(slot, region) + sec * kSector, s_buf, kSector) != ESP_OK) {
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

} // namespace

esp_err_t history_store_init()
{
    s_mtx = xSemaphoreCreateMutex();
    s_buf = static_cast<hist_rec_t *>(heap_caps_malloc(kSector, MALLOC_CAP_DEFAULT));
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "history");
    if (!s_part || !s_buf) {
        ESP_LOGE(TAG, "Partition 'history' fehlt – Verlauf wird nicht gespeichert");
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
        ESP_LOGW(TAG, "Verlaufsspeicher wird eingerichtet (Version %u)", static_cast<unsigned>(kVersion));
        memset(&s_hdr, 0, sizeof(s_hdr)); // Slots werden erst beim Belegen gelöscht
        s_hdr.magic = kMagic;
        s_hdr.version = kVersion;
        write_header();
    }
    for (int i = 0; i < kSlots; i++) {
        for (int r = 0; r < 2; r++) {
            s_next[i][r] = 0;
            s_last[i][r] = 0;
            if (s_hdr.nodes[i] != 0) {
                scan_region(i, r);
            }
        }
    }
    ESP_LOGI(TAG, "Verlaufsspeicher bereit");
    return ESP_OK;
}

esp_err_t history_store_append(uint64_t node_id, const hist_rec_t *rec)
{
    return append(0, node_id, rec);
}

esp_err_t history_store_append_fine(uint64_t node_id, const hist_rec_t *rec)
{
    return append(1, node_id, rec);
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
    return foreach_region(0, node_id, cb, ctx);
}

esp_err_t history_store_foreach_fine(uint64_t node_id, hist_cb_t cb, void *ctx)
{
    return foreach_region(1, node_id, cb, ctx);
}
