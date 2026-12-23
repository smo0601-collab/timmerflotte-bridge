/*
 * Layout der Partition "history" (Version 3, 16 Sensoren):
 *   0x00000           Header (4 KB): Magic, Version, Node-ID je Slot
 *   0x01000 + n*64K   Slot n (n = 0..15):
 *                       40 KB Stundenwerte   (5120 Datensätze ≈ 7 Monate)
 *                       24 KB 5-Minuten-Werte (3072 Datensätze ≈ 10 Tage;
 *                                              bei Tür-/Wassersensoren: Ereignisse)
 *
 *   0x101000          Reserve (40 KB) – Zwischenablage beim Umbau alter Versionen
 *   letzter Sektor    Kopie des Headers (überlebt Stromausfall beim Schreiben des Headers)
 *
 * Version 2 (8 Sensoren à 128 KB) wird beim ersten Start automatisch umgebaut:
 * aus Slot n wird Slot 2n, die jeweils neuesten Datensätze bleiben erhalten.
 *
 * Beide Bereiche sind Ringpuffer. Vor dem Beschreiben eines neuen 4-KB-Sektors wird dieser
 * gelöscht – dabei gehen jeweils die ältesten 512 Datensätze verloren.
 */
#include "history_store.h"
#include "sensor_manager.h"

#include <initializer_list>
#include <stdlib.h>
#include <string.h>

#include <nvs.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "history";

namespace {

constexpr uint32_t kMagic = 0x53484654; // "TFHS"
constexpr uint32_t kVersion = 3;
constexpr size_t kSector = 4096;
constexpr size_t kHeaderSize = kSector;
constexpr size_t kSlotSize = 64 * 1024;
constexpr int kSlots = TF_MAX_NODES;
constexpr uint32_t kEmpty = 0xFFFFFFFF;
constexpr uint32_t kRecsPerSector = kSector / sizeof(hist_rec_t);

struct region_t {
    size_t offset; // innerhalb des Slots
    uint32_t recs;
};
// 0 = Stundenwerte, 1 = 5-Minuten-Werte
constexpr region_t kRegions[2] = {{0, (40 * 1024) / sizeof(hist_rec_t)}, {40 * 1024, (24 * 1024) / sizeof(hist_rec_t)}};

// altes Layout (Version 2) für den Umbau
constexpr int kOldSlots = 8;
constexpr size_t kOldSlotSize = 128 * 1024;
constexpr region_t kOldRegions[2] = {{0, (96 * 1024) / 8}, {96 * 1024, (32 * 1024) / 8}};
struct header_v2_t {
    uint32_t magic;
    uint32_t version;
    uint64_t nodes[kOldSlots];
};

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

uint32_t header_crc()
{
    uint32_t h = 2166136261u; // FNV-1a
    const auto *p = reinterpret_cast<const uint8_t *>(&s_hdr);
    for (size_t i = 0; i < sizeof(s_hdr); i++) h = (h ^ p[i]) * 16777619u;
    return h == kEmpty ? 0 : h;
}

size_t region_offset(int slot, int region)
{
    return kHeaderSize + static_cast<size_t>(slot) * kSlotSize + kRegions[region].offset;
}

constexpr size_t kScratch = kHeaderSize + kSlots * kSlotSize;
size_t mirror_offset() { return s_part->size - kSector; }

/* Erst die Kopie, dann das Original: eine der beiden ist immer vollständig. */
esp_err_t write_header()
{
    esp_err_t err = ESP_OK;
    for (size_t off : {mirror_offset(), static_cast<size_t>(0)}) {
        err = esp_partition_erase_range(s_part, off, kSector);
        if (err == ESP_OK) err = esp_partition_write(s_part, off, &s_hdr, sizeof(s_hdr));
        // Die Magic steht am Anfang, geschrieben wird aufwärts – Prüfsumme deckt halbe Header auf
        const uint32_t crc = header_crc();
        if (err == ESP_OK) err = esp_partition_write(s_part, off + sizeof(s_hdr), &crc, sizeof(crc));
        if (err != ESP_OK) return err;
    }
    return err;
}

/* 0 = ungültig, 1 = gültig ohne Prüfsumme (v1.8.0), 2 = gültig mit Prüfsumme */
int read_header(size_t off, header_t *out)
{
    uint32_t crc = 0;
    esp_partition_read(s_part, off, out, sizeof(*out));
    esp_partition_read(s_part, off + sizeof(*out), &crc, sizeof(crc));
    if (out->magic != kMagic || out->version != kVersion) return 0;
    const header_t keep = s_hdr;
    s_hdr = *out;
    const uint32_t want = header_crc();
    s_hdr = keep;
    return crc == want ? 2 : crc == kEmpty ? 1 : 0;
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

int cmp_rec(const void *a, const void *b)
{
    const uint32_t x = static_cast<const hist_rec_t *>(a)->hour, y = static_cast<const hist_rec_t *>(b)->hour;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* Liest einen alten Bereich, sortiert ihn und liefert die neuesten Werte (max. keep_max). */
uint32_t load_sorted(size_t off, uint32_t recs, uint32_t keep_max, hist_rec_t *buf, hist_rec_t **first)
{
    esp_partition_read(s_part, off, buf, recs * sizeof(hist_rec_t));
    uint32_t n = 0;
    for (uint32_t k = 0; k < recs; k++) {
        if (buf[k].hour != kEmpty) buf[n++] = buf[k];
    }
    qsort(buf, n, sizeof(hist_rec_t), cmp_rec);
    const uint32_t keep = n < keep_max ? n : keep_max;
    *first = buf + (n - keep);
    return keep;
}

/*
 * Version 2 -> 3, jederzeit unterbrechbar. Schritte je altem Slot i (NVS "hs_mig" = 2*i + Phase):
 *   Phase 0: neueste Stundenwerte in die Reserve kopieren (alter Slot bleibt unberührt)
 *   Phase 1: vordere Hälfte des alten Slots (nur alte Stundenwerte) löschen und neu schreiben:
 *            Stundenwerte aus der Reserve, 5-Minuten-Werte aus dem unberührten hinteren Teil
 * Die Zuordnung der Sensoren liegt so lange zusätzlich im NVS ("hs_old").
 */
bool migrate_v2(nvs_handle_t h, const header_v2_t &old)
{
    static_assert(kOldRegions[1].offset >= kSlotSize, "hinterer Teil muss beim Schreiben unberührt bleiben");
    auto *buf = static_cast<hist_rec_t *>(heap_caps_malloc(kOldRegions[0].recs * sizeof(hist_rec_t),
                                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        ESP_LOGE(TAG, "Umbau des Verlaufs nicht möglich (kein Speicher)");
        return false;
    }
    uint8_t step = 0;
    nvs_get_u8(h, "hs_mig", &step);
    ESP_LOGW(TAG, "Verlauf wird auf 16 Sensoren umgebaut (Schritt %u) …", step);
    bool ok = true;
    for (; ok && step < 2 * kOldSlots; step++) {
        const int i = step / 2;
        const size_t base = kHeaderSize + static_cast<size_t>(i) * kOldSlotSize;
        if (old.nodes[i]) {
            hist_rec_t *first = nullptr;
            if (step % 2 == 0) {
                const uint32_t n = load_sorted(base, kOldRegions[0].recs, kRegions[0].recs, buf, &first);
                ok = esp_partition_erase_range(s_part, kScratch, kRegions[0].recs * sizeof(hist_rec_t)) == ESP_OK;
                if (ok && n) ok = esp_partition_write(s_part, kScratch, first, n * sizeof(hist_rec_t)) == ESP_OK;
            } else {
                ok = esp_partition_erase_range(s_part, base, kSlotSize) == ESP_OK;
                uint32_t n = load_sorted(kScratch, kRegions[0].recs, kRegions[0].recs, buf, &first);
                if (ok && n) ok = esp_partition_write(s_part, base, first, n * sizeof(hist_rec_t)) == ESP_OK;
                n = load_sorted(base + kOldRegions[1].offset, kOldRegions[1].recs, kRegions[1].recs, buf, &first);
                if (ok && n) {
                    ok = esp_partition_write(s_part, base + kRegions[1].offset, first, n * sizeof(hist_rec_t)) == ESP_OK;
                }
            }
        }
        if (ok) ok = nvs_set_u8(h, "hs_mig", static_cast<uint8_t>(step + 1)) == ESP_OK && nvs_commit(h) == ESP_OK;
    }
    free(buf);
    if (!ok) {
        ESP_LOGE(TAG, "Umbau unterbrochen – wird beim nächsten Start fortgesetzt");
        return false;
    }
    memset(&s_hdr, 0, sizeof(s_hdr));
    s_hdr.magic = kMagic;
    s_hdr.version = kVersion;
    for (int i = 0; i < kOldSlots; i++) {
        s_hdr.nodes[2 * i] = old.nodes[i];
    }
    if (write_header() != ESP_OK) return false;
    nvs_erase_key(h, "hs_old"); // zuerst: ohne "hs_old" gilt der Umbau als fertig
    nvs_commit(h);
    nvs_erase_key(h, "hs_mig");
    nvs_commit(h);
    ESP_LOGW(TAG, "Umbau fertig");
    return true;
}

/* Lädt den Header; baut bei Bedarf um. false = Speicher in diesem Lauf nicht benutzen. */
bool load_header()
{
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    header_v2_t old;
    size_t len = sizeof(old);
    bool migrate = nvs_get_blob(h, "hs_old", &old, &len) == ESP_OK && len == sizeof(old); // unterbrochener Umbau
    bool ok = true;
    if (!migrate) {
        header_t a, b;
        const int qa = read_header(0, &a), qb = read_header(mirror_offset(), &b);
        if (qa || qb) {
            s_hdr = qa >= qb ? a : b;
            if (qa != 2 || qb != 2 || memcmp(&a, &b, sizeof(a)) != 0) write_header(); // reparieren
        } else {
            esp_partition_read(s_part, 0, &old, sizeof(old));
            if (old.magic == kMagic && old.version == 2) {
                uint8_t legacy = 0;
                if (nvs_get_u8(h, "hs_mig", &legacy) == ESP_OK && legacy) {
                    // Umbau der v1.8.0 wurde mittendrin unterbrochen: fertige Slots haben schon das neue Format
                    nvs_set_u8(h, "hs_mig", static_cast<uint8_t>(legacy * 2));
                } else {
                    nvs_set_u8(h, "hs_mig", 0);
                }
                migrate = nvs_set_blob(h, "hs_old", &old, sizeof(old)) == ESP_OK && nvs_commit(h) == ESP_OK;
                ok = migrate;
            } else {
                ESP_LOGW(TAG, "Verlaufsspeicher wird eingerichtet (Version %u)", static_cast<unsigned>(kVersion));
                memset(&s_hdr, 0, sizeof(s_hdr)); // Slots werden erst beim Belegen gelöscht
                s_hdr.magic = kMagic;
                s_hdr.version = kVersion;
                write_header();
            }
        }
    }
    if (migrate) ok = migrate_v2(h, old);
    nvs_close(h);
    return ok;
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
    if (s_part->size < kScratch + kRegions[0].recs * sizeof(hist_rec_t) + kSector) {
        ESP_LOGE(TAG, "Partition 'history' zu klein");
        s_part = nullptr;
        return ESP_ERR_INVALID_SIZE;
    }

    if (!load_header()) {
        s_part = nullptr; // nichts überschreiben, beim nächsten Start erneut versuchen
        return ESP_FAIL;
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
