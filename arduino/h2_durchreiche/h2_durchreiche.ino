/*
 * H2-Durchreiche – macht den ESP32-S3 zum USB-Programmieradapter für den ESP32-H2.
 *
 * Verkabelung auf dem Board (Espressif-Referenzdesign, bei dir gemessen):
 *   GPIO7  -> H2 Reset (EN)
 *   GPIO8  -> H2 Boot  (GPIO9 des H2)
 *   GPIO17 / GPIO18 -> UART des H2 (Richtung wird automatisch erkannt)
 *
 * Arduino IDE: Board "ESP32S3 Dev Module", USB CDC On Boot "Enabled".
 * Ablauf: hochladen, Seriellen Monitor öffnen und Ergebnis lesen, Monitor SCHLIESSEN,
 * dann mit esptool den H2 flashen (siehe Anleitung).
 */
#include <Arduino.h>

static const int PIN_H2_RESET = 7;
static const int PIN_H2_BOOT = 8;
static const int PIN_A = 17;
static const int PIN_B = 18;
static const uint32_t BAUD = 115200;

static int h2Tx = -1;  // S3-Pin, auf dem der H2 sendet

static void h2EnterDownloadMode()
{
    pinMode(PIN_H2_BOOT, OUTPUT);
    digitalWrite(PIN_H2_BOOT, LOW);   // Boot-Pin low = Download-Modus
    pinMode(PIN_H2_RESET, OUTPUT);
    digitalWrite(PIN_H2_RESET, LOW);  // Reset
    delay(100);
    pinMode(PIN_H2_RESET, INPUT);     // loslassen (Pull-up auf dem Board)
    delay(200);
    pinMode(PIN_H2_BOOT, INPUT);      // Boot-Pin wieder freigeben
}

// Hört gleichzeitig auf beiden Pins und sammelt den Starttext des H2-ROM-Bootloaders.
static void detectDirection(String &textA, String &textB)
{
    Serial1.setRxBufferSize(1024);
    Serial2.setRxBufferSize(1024);
    Serial1.begin(BAUD, SERIAL_8N1, PIN_A, -1);
    Serial2.begin(BAUD, SERIAL_8N1, PIN_B, -1);
    delay(20);
    h2EnterDownloadMode();
    uint32_t t0 = millis();
    while (millis() - t0 < 1000) {
        while (Serial1.available()) { char c = Serial1.read(); if (isprint((unsigned char)c) || c == '\n') textA += c; }
        while (Serial2.available()) { char c = Serial2.read(); if (isprint((unsigned char)c) || c == '\n') textB += c; }
    }
    Serial1.end();
    Serial2.end();
}

void setup()
{
    Serial.setRxBufferSize(4096);
    Serial.begin(BAUD);
    uint32_t t0 = millis();
    while (!Serial && millis() - t0 < 4000) delay(10);
    delay(300);

    String a, b;
    detectDirection(a, b);
    const bool onA = a.indexOf("ESP-ROM") >= 0 || a.indexOf("download") >= 0;
    const bool onB = b.indexOf("ESP-ROM") >= 0 || b.indexOf("download") >= 0;
    h2Tx = onA ? PIN_A : onB ? PIN_B : -1;

    Serial.println();
    Serial.println("================ H2-Durchreiche ================");
    if (h2Tx < 0) {
        Serial.println(" Der H2 hat sich NICHT gemeldet.");
        Serial.printf(" GPIO%d empfing: \"%s\"\n", PIN_A, a.substring(0, 120).c_str());
        Serial.printf(" GPIO%d empfing: \"%s\"\n", PIN_B, b.substring(0, 120).c_str());
        Serial.println(" Bitte diese Ausgabe an Claude schicken.");
        Serial.println("================================================");
        return;
    }
    const int h2Rx = (h2Tx == PIN_A) ? PIN_B : PIN_A;
    Serial.printf(" H2 gefunden und im Download-Modus.\n");
    Serial.printf(" H2 sendet auf GPIO%d, empfaengt auf GPIO%d.\n", h2Tx, h2Rx);
    Serial.printf(" Meldung des H2: \"%s\"\n", (h2Tx == PIN_A ? a : b).substring(0, 120).c_str());
    Serial.println();
    Serial.println(" -> Jetzt den Seriellen Monitor SCHLIESSEN und esptool starten:");
    Serial.println("    esptool.py --chip esp32h2 -p <PORT> -b 115200 --before no_reset --after no_reset \\");
    Serial.println("               write_flash @flash_args");
    Serial.println("    (im Ordner ot_rcp/build ausfuehren)");
    Serial.println("================================================");
    Serial.flush();

    Serial1.setRxBufferSize(4096);
    Serial1.begin(BAUD, SERIAL_8N1, h2Tx, h2Rx);
    // H2 frisch in den Download-Modus bringen, damit esptool sauber startet
    h2EnterDownloadMode();
    while (Serial1.available()) Serial1.read();
}

void loop()
{
    if (h2Tx < 0) {
        delay(1000);
        return;
    }
    uint8_t buf[256];
    size_t n = Serial.available();
    if (n) {
        n = Serial.read(buf, n > sizeof(buf) ? sizeof(buf) : n);
        Serial1.write(buf, n);
    }
    n = Serial1.available();
    if (n) {
        n = Serial1.read(buf, n > sizeof(buf) ? sizeof(buf) : n);
        Serial.write(buf, n);
    }
}
