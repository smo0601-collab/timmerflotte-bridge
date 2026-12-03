#pragma once

#include <stdint.h>
#include <esp_err.h>

/*
 * Langzeitspeicher für Stundenmittelwerte im Flash (Partition "history").
 * Pro Sensor ein Ringpuffer mit 16384 Stunden (~1,9 Jahre).
 */

typedef struct {
    uint32_t hour; // Unix-Zeit / 3600 (UTC)
    int16_t temp;  // 0,01 °C, INT16_MIN = ungültig
    uint16_t hum;  // 0,01 %,  0xFFFF   = ungültig
} hist_rec_t;

typedef void (*hist_cb_t)(const hist_rec_t *rec, void *ctx);

esp_err_t history_store_init();
esp_err_t history_store_append(uint64_t node_id, const hist_rec_t *rec);
void history_store_forget(uint64_t node_id);
esp_err_t history_store_foreach(uint64_t node_id, hist_cb_t cb, void *ctx);
