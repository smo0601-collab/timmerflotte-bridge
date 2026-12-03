# TIMMERFLOTTE-Bridge – IKEA-Sensor direkt am ESP32, ohne Hub, ohne Umbau

Der IKEA TIMMERFLOTTE (Temperatur/Luftfeuchte) bleibt **original** – keine Lötarbeiten,
keine fremde Firmware. Er funkt Matter über Thread, also macht der ESP32 genau das, was
sonst DIRIGERA oder Home Assistant machen:

```
TIMMERFLOTTE ──Thread (802.15.4)──► ESP32-H2 ──UART──► ESP32-S3 ──WLAN──► Browser
                                     (Funkchip)          ├─ Thread Border Router
                                                         ├─ Matter-Controller (Pairing, Subscriptions)
                                                         └─ Webserver + eigene Oberfläche
```

![Weboberfläche (Beispieldaten)](docs/weboberflaeche.png)

## Schnellstart mit fertiger Firmware (Releases)

Getestete Hardware: Board mit **ESP32-S3-N8R2 + ESP32-H2-MINI-1** (Espressif-Referenzbelegung:
S3 GPIO17/18 = UART zum H2, GPIO7 = H2-Reset, GPIO8 = H2-Boot).

1. **H2 vorbereiten (einmalig):** Mit `arduino/h2_finder` prüfen, ob der H2 schon Thread-Firmware
   (RCP) hat. Falls nicht: `arduino/h2_durchreiche` auf den S3 laden und den H2 mit dem
   ESP-IDF-Beispiel `examples/openthread/ot_rcp` über den S3 flashen:
   `esptool --chip esp32h2 -p COMx -b 115200 --before no_reset --after no_reset --no-stub write_flash @flash_args`
2. **Bridge flashen:** Ordner `firmware/` (auch im ZIP jedes [Release](../../releases)) öffnen, dann
   `python -m esptool --chip esp32s3 -p COMx erase_flash` und
   `python -m esptool --chip esp32s3 -p COMx -b 460800 write_flash "@flash_args"`.
   Updates später **ohne** `erase_flash` – WLAN, Sensoren und Einstellungen bleiben erhalten.
3. **WLAN:** serielle Konsole (115200 Baud): `matter esp wifi connect "SSID" "Passwort"`.
   Die Adresse der Weboberfläche erscheint im Log.
4. Im Browser Passwort festlegen, Sensor-Code eingeben, fertig.

## Hardware

**Deine Hardware: ESP32-S3-N8R2 + ESP32-H2-MINI-1** – passt. Die Voreinstellungen sind auf
8 MB Flash und 2 MB Quad-PSRAM gesetzt. Prüfe nur, an welchen S3-Pins der H2 hängt
(Schaltplan/Händlerseite) und trage sie unter `menuconfig → TIMMERFLOTTE Bridge` ein
(Standard: RX = GPIO17, TX = GPIO18). Der H2 muss die RCP-Firmware tragen (siehe unten).

### H2 mit RCP-Firmware flashen

```bash
cd $IDF_PATH/examples/openthread/ot_rcp
idf.py set-target esp32h2
idf.py -p <Port des H2> build flash
```

Hat der H2 keinen eigenen USB-Anschluss, bietet das Board meist einen Umschalter/Jumper oder
Boot-Taster für den H2 – siehe Anleitung des Boards.

### Allgemein

Ein normaler ESP32 (ohne Thread-Funk) reicht **nicht**. Benötigt wird:

| Variante | Teile |
|---|---|
| **Empfohlen** | **ESP Thread Border Router Board** von Espressif (ESP32-S3 + ESP32-H2 auf einer Platine, H2 ist ab Werk als Funkchip/RCP geflasht) |
| Selbstbau | ESP32-S3-DevKitC **mit PSRAM** + ESP32-H2-DevKitM, verbunden: S3 GPIO17 ← H2 TX (GPIO24), S3 GPIO18 → H2 RX (GPIO23), GND ↔ GND. Den H2 vorher mit `$IDF_PATH/examples/openthread/ot_rcp` flashen. |

> Selbstbau mit 8-MB-Octal-PSRAM (z. B. S3 N16R8): in `sdkconfig.defaults` `CONFIG_SPIRAM_MODE_QUAD=y` durch `CONFIG_SPIRAM_MODE_OCT=y` ersetzen.

## Software einrichten (einmalig)

```bash
# ESP-IDF v5.4.1
git clone -b v5.4.1 --recursive https://github.com/espressif/esp-idf.git
cd esp-idf && ./install.sh esp32s3 esp32h2 && . ./export.sh && cd ..

# esp-matter v1.4 (lädt connectedhomeip mit, dauert eine Weile)
git clone -b release/v1.4 --recursive https://github.com/espressif/esp-matter.git
cd esp-matter && ./install.sh && . ./export.sh && cd ..
```

In jedem neuen Terminal: `. esp-idf/export.sh && . esp-matter/export.sh`

## Bauen & flashen

```bash
cd timmerflotte-bridge

# 1) Matter-Root-Zertifikate sind in ./paa_cert bereits enthalten (inkl. IKEA).
#    Aktualisieren (optional): python3 tools/fetch_paa.py

# 2) WLAN eintragen: Menü "TIMMERFLOTTE Bridge"
idf.py set-target esp32s3
idf.py menuconfig

# 3) Bauen und flashen (beim ersten Mal erase-flash)
idf.py build
idf.py -p /dev/ttyACM0 erase-flash flash monitor
```

Im Log erscheint nach der WLAN-Verbindung:

```
I (…) app_main:  Weboberfläche: http://192.168.1.42/
```

Beim ersten Start legt die Bridge automatisch ein eigenes Thread-Netz „TimmerflotteESP“ an.

## Sensor verbinden

1. Ist der Sensor schon mit DIRIGERA / Home Assistant / Apple / Google verbunden, dort
   entfernen und den Sensor laut IKEA-Anleitung auf Werkseinstellungen zurücksetzen
   (ein Thread-Gerät kann nur in **einem** Thread-Netz sein).
2. Batterien einlegen → der Sensor ist 15 Minuten im Pairing-Modus.
3. Weboberfläche öffnen, Code aus der Anleitung eingeben (11-stelliger Zahlencode oder
   QR-Inhalt `MT:…`), Namen vergeben, **Verbinden**. Sensor dabei in Bluetooth-Reichweite
   (< 2 m) der Bridge halten.
4. Nach ca. 30–90 Sekunden ist er eingerichtet; die ersten Werte kommen kurz danach.

Die Bridge merkt sich die Sensoren (NVS) und baut die Verbindungen nach einem Neustart
selbstständig wieder auf.

## Passwort, Langzeitverlauf, E-Mail

- **Passwortschutz:** Beim ersten Öffnen Benutzername/Passwort festlegen (HTTP Basic Auth).
  Vergessen? Serielle Konsole: `webpass` (Schutz entfernen) oder `webpass admin NeuesPasswort`.
- **Verlauf:** 24 h im 5-Minuten-Raster (RAM), dazu Stundenmittel im Flash (Partition `history`,
  ca. 1,9 Jahre je Sensor). Ansichten Woche/Monat/Jahr, Export als CSV (Excel, deutsches Format).
  Die Uhrzeit kommt per NTP (`pool.ntp.org`), Zeitzone Deutschland inkl. Sommerzeit.
- **E-Mail:** SMTP über SSL/TLS (Port 465). Regeln: Luftfeuchte hoch/niedrig, Temperatur
  hoch/niedrig (mit Mindestdauer), Batterie schwach, Sensor stumm. Erinnerung und Entwarnung
  einstellbar, Testmail-Knopf. Das Mail-Passwort liegt unverschlüsselt im NVS des ESP32.

## Weboberfläche & API

Die Oberfläche (`main/web/index.html`) ist in die Firmware eingebettet und braucht kein Internet.
Pro Sensor: Temperatur, Luftfeuchte mit Komfort-Hinweis, Batterie, letzte Meldung, 24-h-Verlauf.

| Methode | Pfad | Inhalt |
|---|---|---|
| GET | `/api/state` | Thread-Status, Pairing-Status, alle Sensoren |
| GET | `/api/history?node=1001` | 24-h-Verlauf (5-min-Raster) |
| POST | `/api/pair` | `{"code":"…","name":"Bad"}` |
| POST | `/api/rename` | `{"node":"1001","name":"Küche"}` |
| POST | `/api/remove` | `{"node":"1001"}` |

**Oberfläche ohne Hardware anpassen:** `python3 tools/mock_server.py` → http://localhost:8000
(simuliert Sensoren, Verlauf und Pairing; Code `00000000000` simuliert einen Fehlschlag).
Nach Änderungen an `index.html` neu bauen und flashen.

## Projektstruktur

```
main/app_main.cpp        Start: OTBR, Matter-Controller, WLAN, Webserver
main/thread_network.cpp  Thread-Netz anlegen/starten, Dataset auslesen
main/sensor_manager.cpp  Pairing, Subscriptions (0x0402, 0x0405, 0x002F), Verlauf, NVS
main/web_server.cpp      HTTP-Server + JSON-API
main/web/index.html      Weboberfläche
tools/fetch_paa.py       PAA-Root-Zertifikate aus dem CSA-DCL laden
tools/mock_server.py     Test-Server für die Oberfläche
```

## Fehlersuche

| Meldung | Ursache / Lösung |
|---|---|
| „Geräte-Attestierung fehlgeschlagen“ | `python3 tools/fetch_paa.py` ausführen, neu bauen + flashen |
| „Bluetooth-Verbindung fehlgeschlagen“ | Code prüfen; Pairing-Fenster (15 min) abgelaufen → Batterien kurz raus und wieder rein; näher an die Bridge |
| „Thread-Netz ist noch nicht bereit“ | WLAN verbunden? Status oben rechts muss „leader“ zeigen (`matter esp ot_cli state` in der Konsole) |
| Sensor „nicht erreichbar“ | Batterie, Abstand. Die Bridge versucht es automatisch jede Minute erneut |
| Andere WLAN-Daten | Serielle Konsole: `matter esp wifi connect <ssid> <passwort>` |
| Alles zurücksetzen | `idf.py erase-flash` und neu flashen (Sensoren dann zurücksetzen und neu verbinden) |

Die serielle Konsole (`matter esp …`) bleibt für Diagnose aktiv, z. B.
`matter esp controller read-attr 0x1001 0xFFFF 0x0402 0x0000`.

## Hinweise zum Selbstbauen mit ESP-IDF v5.4.5

esp-matter v1.4 ist auf IDF v5.4.1 abgestimmt. Mit v5.4.5 braucht es eine kleine Korrektur in
`esp-matter/connectedhomeip/connectedhomeip/config/esp32/components/chip/CMakeLists.txt`:
direkt unter `idf_component_get_property(bt_lib bt COMPONENT_LIB)` die Zeile
`idf_component_get_property(bt_dir bt COMPONENT_DIR)` einfügen und `-lbtdm_app` ersetzen durch
`-L${bt_dir}/controller/lib_esp32c3_family/${target_name} -lbtdm_app`.

## Hinweise

- Basis: `esp-matter/examples/controller` (OTBR-Variante), API-Stand esp-matter **v1.4**.
  Neuere esp-matter-Versionen haben eine geänderte Controller-API – dann bitte bei v1.4 bleiben.
- „Entfernen“ in der Oberfläche löscht den Sensor nur auf der Bridge. Vor einem erneuten
  Verbinden den Sensor zurücksetzen.
- Der Verlauf liegt im RAM und beginnt nach einem Neustart neu.
