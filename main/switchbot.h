#pragma once
/*
 * SwitchBot-Thermometer: Auswertung der Bluetooth-Rundsendungen (reine Rechenlogik, ohne ESP-IDF).
 *
 * Herstellerdaten (0xFF), Firmenkennung 0x0969:
 *   [0..1] 69 09   [2..7] MAC   [8..9] Zähler/Status
 *   [10] Bit 0-3: Zehntelgrad   [11] Bit 7: 1 = plus, Bit 0-6: ganze Grad   [12] Bit 0-6: Luftfeuchte in %
 * Dienstdaten (0x16), UUID 0xFD3D – kommen nur in der Antwort auf eine aktive Suche:
 *   [0..1] 3D FD   [2] Bit 0-6: Gerätetyp   [4] Bit 0-6: Batterie in %
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct sb_adv_t {
    bool has_mac;      // Herstellerdaten eines SwitchBot-Geräts vorhanden
    uint64_t mac;      // z. B. 0xF9666B959CEA
    bool has_values;   // Temperatur + Feuchte plausibel
    int16_t temp;      // 0,01 °C
    uint16_t hum;      // 0,01 %
    bool has_service;  // Dienstdaten vorhanden
    char type;         // 'w' = Outdoor Meter, 'T'/'t' = Meter, 'i' = Meter Plus, '4'/'5' = Meter Pro
    int8_t battery;    // %, -1 = unbekannt
};

/* Nur diese Gerätetypen sind Thermometer; andere (Bot, Curtain, Schloss …) nutzen dieselbe Firmenkennung. */
inline const char *sb_model(char type)
{
    switch (type) {
    case 'w': return "SwitchBot Outdoor Meter";
    case 'T':
    case 't': return "SwitchBot Meter";
    case 'i': return "SwitchBot Meter Plus";
    case '4': return "SwitchBot Meter Pro";
    case '5': return "SwitchBot Meter Pro CO2";
    default: return nullptr;
    }
}

/* Zerlegt ein Bluetooth-Paket (Folge aus Länge, Art, Daten). false = nicht von SwitchBot. */
inline bool sb_parse(const uint8_t *d, size_t len, sb_adv_t *out)
{
    memset(out, 0, sizeof(*out));
    out->battery = -1;
    if (!d) {
        return false;
    }
    size_t p = 0;
    while (p + 1 < len) {
        const size_t l = d[p]; // Länge inkl. Art-Byte
        if (l == 0 || p + 1 + l > len) {
            break;
        }
        const uint8_t kind = d[p + 1];
        const uint8_t *v = d + p + 2;
        const size_t n = l - 1;
        if (kind == 0xFF && n >= 13 && v[0] == 0x69 && v[1] == 0x09) {
            out->has_mac = true;
            for (int i = 0; i < 6; i++) {
                out->mac = (out->mac << 8) | v[2 + i];
            }
            const int tenth = v[10] & 0x0F, deg = v[11] & 0x7F, hum = v[12] & 0x7F;
            int t = deg * 100 + tenth * 10;
            if (!(v[11] & 0x80)) {
                t = -t;
            }
            // 0,0 °C bei 0 % sendet der Sensor vor der ersten Messung
            if (tenth <= 9 && hum <= 100 && t >= -5000 && t <= 9000 && !(t == 0 && hum == 0)) {
                out->has_values = true;
                out->temp = static_cast<int16_t>(t);
                out->hum = static_cast<uint16_t>(hum * 100);
            }
        } else if (kind == 0x16 && n >= 5 && v[0] == 0x3D && v[1] == 0xFD) {
            out->has_service = true;
            out->type = static_cast<char>(v[2] & 0x7F);
            const int b = v[4] & 0x7F;
            out->battery = b <= 100 ? static_cast<int8_t>(b) : -1;
        }
        p += 1 + l;
    }
    return out->has_mac || out->has_service;
}
