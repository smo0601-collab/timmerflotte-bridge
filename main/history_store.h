#pragma once

#include <stdint.h>
#include <esp_err.h>

/*
 * Langzeitspeicher für Stundenmittelwerte im Flash (Partition "history").
 * Pro Sensor: Stundenwerte (~1,4 Jahre) und 5-Minuten-Werte (~14 Tage).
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

/* 5-Minuten-Werte (~14 Tage); im Feld "hour" steht hier Unix-Zeit / 300. */
esp_err_t history_store_append_fine(uint64_t node_id, const hist_rec_t *rec);
esp_err_t history_store_foreach_fine(uint64_t node_id, hist_cb_t cb, void *ctx);
