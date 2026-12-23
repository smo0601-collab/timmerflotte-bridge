#pragma once

#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

typedef struct {
    bool ready;          // OpenThread-Instanz vorhanden
    bool has_dataset;    // aktives Dataset vorhanden
    char role[16];       // disabled / detached / child / router / leader
    char network_name[17];
    uint16_t pan_id;
    uint8_t channel;
} thread_net_info_t;

/** Legt beim ersten Start ein neues Thread-Netz an (falls keins existiert) und startet es. */
esp_err_t thread_net_ensure_started();

/** Kopiert die aktiven Dataset-TLVs. *len: rein = Puffergröße, raus = Länge. */
bool thread_net_get_active_tlvs(uint8_t *buf, size_t *len);

void thread_net_get_info(thread_net_info_t *out);

/** Funkstärke eines direkt verbundenen Sensors anhand seiner IPv6-Adresse. false = nicht direkt verbunden. */
bool thread_net_child_signal(const uint8_t ip6[16], int8_t *rssi, uint8_t *lqi);
