# TIMMERFLOTTE-Bridge – IKEA-Matter-Sensoren direkt am ESP32, ohne Hub

IKEA-Sensoren mit **Matter über Thread** (TIMMERFLOTTE, MYGGBETT, KLIPPBOK) laufen hier
**ohne DIRIGERA, ohne Home Assistant, ohne Cloud**, und ohne Umbau am Sensor.
Ein ESP32-S3 mit ESP32-H2 übernimmt Thread-Border-Router und Matter-Controller und
liefert eine eigene Weboberfläche.

![Weboberfläche (Beispieldaten)](docs/weboberflaeche.png)

```
Sensor ──Thread──► ESP32-H2 ──UART──► ESP32-S3 ──WLAN──► Browser / E-Mail
                    (Funk)             Thread-Border-Router + Matter-Controller + Webserver
```

## Funktionen

| | |
|---|---|
| **TIMMERFLOTTE** | Temperatur, Luftfeuchte mit Komfort-Hinweis, Batterie |
| **MYGGBETT** | Tür/Fenster offen oder geschlossen, seit wann |
| **KLIPPBOK** | Trocken oder Wasser erkannt (Karte wird rot) |
| **SwitchBot (Bluetooth)** | Thermometer für draußen: Outdoor Meter (W3400010), außerdem Meter, Meter Plus, Meter Pro. Ohne SwitchBot-Hub und ohne Kopplung, die Bridge hört die Rundsendungen mit. Als **Außensensor** geführte Geräte lösen keine Feuchte-/Temperaturmeldungen aus. |
| **Verlauf** | Bis zu **16 Sensoren**. 24 h im 5-Minuten-Raster (~10 Tage gespeichert), Woche/Monat/Gesamt aus Stundenwerten (~7 Monate), CSV-Export. Alles im Flash, übersteht Updates und Stromausfall. |
| **Online-Update** | Die Bridge sucht alle 12 Stunden auf GitHub nach einem neuen Release und zeigt „Update verfügbar“. Ein Klick lädt die Firmware per WLAN (HTTPS) und installiert sie – mit automatischer Rückkehr zur alten Version, falls die neue nicht startet. Manuelles Hochladen der .bin geht weiterhin. |
| **Sensordetails** | Klick auf einen Sensor öffnet alle gesammelten Daten: großes Diagramm (Temperatur + Luftfeuchte, 24 h/7 Tage/30 Tage/Gesamt) mit Tooltip, Min/Max/Ø mit Uhrzeit, Zeit im Wohlfühlbereich, Werteliste, CSV. Tür/Wasser: Zeitleiste, Anzahl, Dauer, Ereignisliste (jede Änderung wird mit Uhrzeit im Flash gespeichert, ~3000 Ereignisse). |
| **Funk & Diagnose** | Funkstärke je Sensor (dBm), Taupunkt und Schimmel-Hinweis, WLAN-Empfang und freier Speicher. Erreichbar auch unter `http://timmerflotte.local`. |
| **Benachrichtigungen** | Regeln je Sensortyp (KLIPPBOK Wasser sofort, MYGGBETT Tür zu lange offen, TIMMERFLOTTE Luftfeuchte/Temperatur mit Mindestdauer, alle: Batterie schwach, Sensor stumm). Je Regel und je Sensor wählbar: E-Mail und/oder Aktion. Übersicht der aktiven Alarme. Fehlgeschlagene Zustellungen werden bis zu 24 h wiederholt. |
| **E-Mail** | SMTP über SSL/TLS (Port 465), mit Erinnerung, Entwarnung und Testmail. |
| **Wordclock** | Zeigt Alarme auf der [Wordclock](https://github.com/smo0601-collab/Wordclock): Wort „ALARM“, solange ein Alarm besteht, Laufschrift je Meldung mit Sensorname und Messwert (z. B. „Bad: Luftfeuchte 72 % - lüften!“), eigene Texte je Sensor, Entwarnung einmal (laufende Laufschrift wird abgebrochen). Testknöpfe je Sensor. |
| **Weitere Adressen** | HTTP-Aufrufe bei Alarm/Entwarnung (z. B. Shelly/Tasmota-Lampe). Platzhalter `{name}`, `{what}`, `{value}`, Basic-Auth über `http://user:pass@host/…`, `.local`-Namen per mDNS. |
| **Sicherheit** | Passwortschutz der Oberfläche (HTTP Basic Auth). Vergessen? Konsole: `webpass` |
| **Updates** | Firmware-Update direkt im Browser, mit automatischem Zurückspringen, falls eine neue Version nicht startet |
| **Gehäuse** | 3D-Druck für die Wand (Schlüsselloch für eine Schraube, Bohrschablone als PDF) mit IKEA-SKÅDIS-Haken oder mit stabilem Standfuß für den Tisch, Kaminlüftung, Lichtschacht über der roten LED, M3-verschraubt (`gehaeuse/`) |

## Hardware

**ESP Thread Border Router / Zigbee Gateway Board** (ESP32-S3-N8R2 + ESP32-H2-MINI-1), Espressif-Referenzbelegung:
S3 GPIO17 ← H2 TX, GPIO18 → H2 RX, GPIO7 = H2-Reset, GPIO8 = H2-Boot. Stromversorgung über **USB2** (S3).

## Schnellstart (fertige Firmware aus `firmware/` oder dem Release)

1. **H2 vorbereiten (einmalig).** Mit `arduino/h2_finder` prüfen, ob der H2 schon Thread-Firmware (RCP) hat.
   Falls nicht: `arduino/h2_durchreiche` auf den S3 laden, ESP-IDF-Beispiel `examples/openthread/ot_rcp` für
   `esp32h2` bauen und über den S3 flashen:
   `esptool.py --chip esp32h2 -p COMx -b 115200 --before no_reset --after no_reset --no-stub write_flash "@flash_args"`
2. **Bridge flashen (einmalig per USB):**
   `python -m esptool --chip esp32s3 -p COMx erase_flash` (nur bei Erstinstallation), dann
   `python -m esptool --chip esp32s3 -p COMx -b 460800 write_flash "@flash_args"` im Ordner `firmware/`.
3. **WLAN:** serielle Konsole (115200 Baud): `matter esp wifi connect "SSID" "Passwort"`.
   Die Adresse der Weboberfläche steht im Log.
4. Im Browser **Passwort festlegen**, **Sensortyp wählen**, Code eingeben, **Verbinden**.
5. **Spätere Updates:** Weboberfläche → *Firmware-Update* → `timmerflotte_bridge.bin`.

**Sensor koppeln:** Die weiße LED im Batteriefach muss pulsieren. Sonst Systemtaste 10 s halten (Werksreset).
Sensor beim Koppeln direkt neben die Bridge legen. Eine laufende Suche lässt sich abbrechen.

**SwitchBot-Thermometer hinzufügen:** Sensortyp „SwitchBot“ wählen, **Suchen**, Namen eintragen, **Hinzufügen**.
Die Bridge lauscht danach einmal pro Minute für höchstens 12 Sekunden. Nach 15 Minuten ohne Empfang gilt der Sensor als
nicht erreichbar. Während ein IKEA-Sensor gekoppelt wird, pausiert der Empfang.

## Selbst bauen

ESP-IDF **v5.4.5** + esp-matter **release/v1.4** (Linux/WSL). Nötige Korrekturen:

- `connectedhomeip/.../config/esp32/components/chip/CMakeLists.txt`: unter
  `idf_component_get_property(bt_lib bt COMPONENT_LIB)` die Zeile
  `idf_component_get_property(bt_dir bt COMPONENT_DIR)` ergänzen und `-lbtdm_app` durch
  `-L${bt_dir}/controller/lib_esp32c3_family/${target_name} -lbtdm_app` ersetzen (IDF 5.4.5 statt 5.4.1).
- esp-matter v1.4 übergibt im Kopplungs-Callback Node-ID und Fabric-Index vertauscht
  (`ScopedNodeId(fabricIndex, nodeId)`). Die Bridge nutzt deshalb ihre selbst vergebene Node-ID.
- `CONFIG_MDNS_MAX_SERVICES=40` (in `sdkconfig.defaults`). Mit 10 Plätzen sind neue Thread-Sensoren nach
  einigen Kopplungen nicht mehr per DNS-SD auffindbar (Kopplung scheitert in Schritt 30, Fehler 0x32).

```bash
idf.py set-target esp32s3 && idf.py build
```

Die Oberfläche lässt sich ohne Hardware entwickeln: `python3 tools/mock_server.py` → http://localhost:8000

## Speicheraufteilung (8 MB)

| Partition | Offset | Größe | Inhalt |
|---|---|---|---|
| nvs | 0x9000 | 24 KB | WLAN, Sensoren, Matter-Schlüssel, Einstellungen |
| otadata | 0x10000 | 8 KB | welcher App-Slot startet |
| ota_0 / ota_1 | 0x20000 / 0x350000 | je 3,2 MB | Firmware (Update im Wechsel) |
| paa_cert | 0x680000 | 256 KB | Matter-PAA-Stammzertifikate (inkl. IKEA) |
| history | 0x6C0000 | 1,06 MB | Verlauf: je Sensor Stunden- und 5-Minuten-Ring |

## API

`GET /api/state` · `GET /api/history?node=ID&range=day|week|month|year` · `GET /api/export.csv?node=ID` ·
`POST /api/pair` `{"code","name","type":"climate|contact|leak"}` · `POST /api/pair/cancel` ·
`GET /api/ble` · `POST /api/ble/search` `{"on"}` · `POST /api/ble/add` `{"mac","name","outdoor"}` ·
`POST /api/outdoor` `{"node","outdoor"}` · `POST /api/rename` · `POST /api/remove` · `GET/POST /api/alerts` · `POST /api/alerts/test` ·
`GET /api/version` · `POST /api/update` (Firmware-Binary) · `GET /api/auth` · `POST /api/password`

## Projektstruktur

```
main/app_main.cpp        Start: OTBR, Matter-Controller, WLAN, NTP, Webserver
main/thread_network.cpp  Thread-Netz anlegen/starten
main/sensor_manager.cpp  Kopplung, Subscriptions, Sensortypen, Verlauf
main/ble_sensors.cpp     SwitchBot-Thermometer per Bluetooth (Auswertung: switchbot.h)
main/history_store.cpp   Ringpuffer im Flash
main/alerts.cpp          Benachrichtigungen: Regeln, E-Mail (SMTP/TLS), Wordclock, HTTP-Aktionen
main/web_auth.cpp        Passwortschutz + Konsolenbefehl webpass
main/web_server.cpp      HTTP-API, Firmware-Update
main/web/index.html      Weboberfläche
arduino/                 H2-Finder und H2-Durchreiche (Board-Diagnose, H2 flashen)
gehaeuse/                3D-Druck-Gehäuse (STL + OpenSCAD)
tools/                   fetch_paa.py, mock_server.py
firmware/                fertige Binärdateien + flash_args
```
