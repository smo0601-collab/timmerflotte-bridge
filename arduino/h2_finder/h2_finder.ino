/*
 * H2-Finder – findet heraus, wie der ESP32-H2 mit dem ESP32-S3 verbunden ist
 * und ob auf dem H2 die Thread-Funk-Firmware (OpenThread RCP) läuft.
 *
 * Arduino IDE:
 *   Board:            "ESP32S3 Dev Module"
 *   USB CDC On Boot:  "Enabled"   (Ausgabe über den USB-Anschluss)
 *   Flash Size:       8MB,  PSRAM: "QSPI PSRAM"
 * Hochladen, Seriellen Monitor auf 115200 Baud öffnen, ggf. RESET drücken.
 *
 * Das Programm verändert nichts dauerhaft – es liest nur Pins und sendet eine
 * harmlose Versionsabfrage.
 */
#include <Arduino.h>

// Pins, an denen der H2 sinnvoll hängen kann (ohne Flash/PSRAM 26-32, USB 19/20).
static const uint8_t kCandidates[] = {1,  2,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                      16, 17, 18, 21, 38, 39, 40, 41, 42, 47, 48,
#if ARDUINO_USB_CDC_ON_BOOT
                                      43, 44,  // UART0-Pins sind nur frei, wenn die Ausgabe über USB läuft
#endif
};
static const uint32_t kBauds[] = {460800, 115200};

static uint8_t highPins[32], otherPins[32];
static int nHigh = 0, nOther = 0;

// ---------- Spinel/HDLC: "Welche Firmware-Version hast du?" ----------
static uint16_t fcsUpdate(uint16_t fcs, uint8_t b)
{
    fcs ^= b;
    for (int i = 0; i < 8; i++) fcs = (fcs & 1) ? (fcs >> 1) ^ 0x8408 : (fcs >> 1);
    return fcs;
}

static void writeEscaped(HardwareSerial &s, uint8_t b)
{
    if (b == 0x7E || b == 0x7D || b == 0x11 || b == 0x13 || b == 0xF8) {
        s.write(0x7D);
        s.write(b ^ 0x20);
    } else {
        s.write(b);
    }
}

static void sendVersionRequest(HardwareSerial &s)
{
    const uint8_t frame[] = {0x81, 0x02, 0x02};  // Header, CMD_PROP_VALUE_GET, PROP_NCP_VERSION
    uint16_t fcs = 0xFFFF;
    s.write(0x7E);
    for (uint8_t b : frame) {
        fcs = fcsUpdate(fcs, b);
        writeEscaped(s, b);
    }
    fcs ^= 0xFFFF;
    writeEscaped(s, fcs & 0xFF);
    writeEscaped(s, fcs >> 8);
    s.write(0x7E);
    s.flush();
}

// Liest eine Antwort und extrahiert den Versionstext. true = gültige Spinel-Antwort.
static bool readVersion(HardwareSerial &s, String &version, uint32_t timeoutMs)
{
    uint8_t buf[200];
    int len = 0;
    bool inFrame = false, esc = false;
    uint32_t t0 = millis();
    while (millis() - t0 < timeoutMs) {
        if (!s.available()) continue;
        uint8_t b = s.read();
        if (b == 0x7E) {
            if (inFrame && len >= 5) {
                uint16_t fcs = 0xFFFF;
                for (int i = 0; i < len; i++) fcs = fcsUpdate(fcs, buf[i]);
                if (fcs == 0xF0B8 && buf[1] == 0x06 && buf[2] == 0x02) {  // CMD_PROP_VALUE_IS, NCP_VERSION
                    version = "";
                    for (int i = 3; i < len - 2 && buf[i]; i++) version += (char)buf[i];
                    return true;
                }
            }
            inFrame = true;
            len = 0;
            esc = false;
            continue;
        }
        if (!inFrame) continue;
        if (b == 0x7D) { esc = true; continue; }
        if (esc) { b ^= 0x20; esc = false; }
        if (len < (int)sizeof(buf)) buf[len++] = b;
    }
    return false;
}

// ---------- Pins einordnen ----------
static void classifyPins()
{
    for (uint8_t p : kCandidates) {
        pinMode(p, INPUT_PULLDOWN);
        delay(2);
        int withDown = digitalRead(p);
        pinMode(p, INPUT_PULLUP);
        delay(2);
        int withUp = digitalRead(p);
        pinMode(p, INPUT);
        if (withDown && withUp) highPins[nHigh++] = p;   // aktiv High (z. B. TX des H2)
        else if (!withDown && withUp) otherPins[nOther++] = p; // offen/Eingang
    }
    Serial.print("Pins mit High-Pegel (moegliches H2-TX): ");
    for (int i = 0; i < nHigh; i++) Serial.printf("%d ", highPins[i]);
    Serial.println();
}

static bool probe(uint8_t rx, uint8_t tx, uint32_t baud, String &version)
{
    Serial1.begin(baud, SERIAL_8N1, rx, tx);
    delay(5);
    while (Serial1.available()) Serial1.read();
    sendVersionRequest(Serial1);
    bool ok = readVersion(Serial1, version, 40);
    Serial1.end();
    pinMode(rx, INPUT);
    pinMode(tx, INPUT);
    return ok;
}

static bool searchRcp()
{
    for (uint32_t baud : kBauds) {
        Serial.printf("Suche bei %lu Baud ...\n", (unsigned long)baud);
        for (int r = 0; r < nHigh; r++) {
            const uint8_t rx = highPins[r];
            for (int pass = 0; pass < 2; pass++) {
                const uint8_t *list = pass ? otherPins : highPins;
                const int n = pass ? nOther : nHigh;
                for (int t = 0; t < n; t++) {
                    const uint8_t tx = list[t];
                    if (tx == rx) continue;
                    String version;
                    if (probe(rx, tx, baud, version)) {
                        Serial.println();
                        Serial.println("==================== GEFUNDEN ====================");
                        Serial.printf(" H2 antwortet mit Thread-Firmware (RCP): %s\n", version.c_str());
                        Serial.printf(" S3 RX = GPIO%d   (verbunden mit H2 TX)\n", rx);
                        Serial.printf(" S3 TX = GPIO%d   (verbunden mit H2 RX)\n", tx);
                        Serial.printf(" Baudrate        = %lu\n", (unsigned long)baud);
                        Serial.println();
                        Serial.println(" -> In der Bridge: idf.py menuconfig -> TIMMERFLOTTE Bridge");
                        Serial.printf("    RX-Pin = %d, TX-Pin = %d eintragen. Der H2 muss NICHT geflasht werden.\n", rx, tx);
                        if (baud != 460800) {
                            Serial.println("    Achtung: Baudrate ist nicht 460800 - bitte melden, dann passe ich das an.");
                        }
                        Serial.println("==================================================");
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// Falls der H2 eine andere Firmware hat, gibt er evtl. Text aus – kurz mithören.
static void listenForText()
{
    Serial.println("Hoere auf den High-Pins nach Textausgaben (je 1,5 s) ...");
    for (int r = 0; r < nHigh; r++) {
        Serial1.begin(115200, SERIAL_8N1, highPins[r], -1);
        String txt;
        uint32_t t0 = millis();
        while (millis() - t0 < 1500) {
            while (Serial1.available()) {
                char c = Serial1.read();
                if (isprint((unsigned char)c) || c == '\n') txt += c;
            }
        }
        Serial1.end();
        if (txt.length() > 5) {
            Serial.printf(" GPIO%d sendet Text: \"%s\"\n", highPins[r], txt.substring(0, 160).c_str());
        }
    }
}

void setup()
{
    Serial.begin(115200);
    uint32_t t0 = millis();
    while (!Serial && millis() - t0 < 5000) delay(10);
    delay(500);

    Serial.println();
    Serial.println("================ H2-Finder ================");
    Serial.printf("Chip: %s Rev %d, Flash: %lu MB, PSRAM: %lu KB\n", ESP.getChipModel(), ESP.getChipRevision(),
                  (unsigned long)(ESP.getFlashChipSize() / (1024 * 1024)), (unsigned long)(ESP.getPsramSize() / 1024));
    delay(1500);  // H2 Zeit zum Starten geben

    classifyPins();
    if (nHigh == 0) {
        Serial.println("Kein Pin mit High-Pegel gefunden - der H2 ist vermutlich nicht per UART am S3.");
    } else if (searchRcp()) {
        return;
    }

    Serial.println();
    Serial.println("=============== NICHT GEFUNDEN ===============");
    Serial.println(" Der H2 antwortet nicht mit Thread-Firmware.");
    Serial.println(" Wahrscheinlich ist auf dem H2 noch keine RCP-Firmware.");
    listenForText();
    Serial.println();
    Serial.println(" Naechster Schritt: Hat das Board ZWEI USB-Anschluesse? Dann haengt einer am H2.");
    Serial.println(" Beide Ports einstecken und schauen, welcher als 'ESP32-H2' erkannt wird");
    Serial.println(" (z. B. mit 'esptool.py chip_id' oder in der Arduino IDE: Werkzeuge -> Board-Info).");
    Serial.println(" Diese Ausgabe bitte komplett kopieren und an Claude schicken.");
    Serial.println("==============================================");
}

void loop() {}
