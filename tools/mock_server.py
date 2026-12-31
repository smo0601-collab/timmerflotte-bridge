#!/usr/bin/env python3
"""
Mock der Bridge-API, um die Weboberfläche ohne Hardware zu testen/anzupassen.

    python3 tools/mock_server.py      ->  http://localhost:8000

Liefert main/web/index.html aus und simuliert zwei Sensoren, Verlauf und ein Pairing
(jeder Code außer "00000000000" klappt nach ca. 8 Sekunden).
"""
import json
import math
import random
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

INDEX = Path(__file__).resolve().parent.parent / "main" / "web" / "index.html"
START = time.time()

def mock_events(sid):
    """Erfundene Zustandswechsel für die Vorschau (Tür: 0 = offen, Wasser: 1 = nass)."""
    import random
    rnd = random.Random(int(sid, 16))
    now = int(time.time())
    t = now - 40 * 86400
    ev = []
    door = sensors[sid].get("type") == "contact"
    if not sensors[sid].get("type") in ("contact", "leak"):
        return []
    while t < now - 600:
        if door:
            t += rnd.randint(2 * 3600, 20 * 3600)
            if t >= now - 600:
                break
            ev.append([t, 0])
            t += rnd.randint(60, 1800)
            ev.append([t, 1])
        else:
            t += rnd.randint(5 * 86400, 12 * 86400)
            if t >= now - 600:
                break
            ev.append([t, 1])
            t += rnd.randint(300, 3600)
            ev.append([t, 0])
    return [e for e in ev if e[0] < now]


ui_order = {"sort": "manual", "order": []}
online = {"current": "1.6.6", "latest": "", "available": False, "asset": "", "notes": "", "state": "idle",
          "error": "", "progress": 0, "checked": 0}


sensors = {
    "1001": {"name": "Wohnzimmer", "base_t": 21.4, "base_h": 46.0, "battery": 92.5, "online": True},
    "1002": {"name": "Bad", "base_t": 22.8, "base_h": 66.0, "battery": 18.0, "online": True},
    "1003": {"name": "Balkontür", "type": "contact", "state": False, "battery": 80.0, "online": True},
    "1004": {"name": "Waschmaschine", "type": "leak", "state": False, "battery": 95.0, "online": True},
}
ble = {"until": 0, "start": 0}
BLE_DEVICES = [
    {"mac": "F9666B959CEA", "model": "SwitchBot Outdoor Meter", "temp": -3.4, "hum": 91, "battery": 100, "rssi": -79, "outdoor": True, "after": 3},
    {"mac": "DCF87006AD23", "model": "SwitchBot Meter Plus", "temp": 22.6, "hum": 41, "battery": None, "rssi": -58, "outdoor": False, "after": 7},
]
pairing = {"state": "idle", "msg": "", "until": 0, "name": "", "ok": True}
next_id = 0x1003
auth = {"set": False}
alerts = {"enabled": False, "host": "", "port": 465, "user": "", "pass_set": False, "from": "", "to": "",
          "repeat_h": 12, "clear_mail": True, "hum_high": 65, "hum_low": 35, "temp_high": 28, "temp_low": 12,
          "delay_min": 30, "batt_low": 15, "offline_h": 2, "door_min": 10,
          "hum_high_mail": True, "hum_high_act": False, "hum_low_mail": False, "hum_low_act": False,
          "temp_high_mail": False, "temp_high_act": False, "temp_low_mail": False, "temp_low_act": False,
          "batt_mail": True, "batt_act": False, "offline_mail": True, "offline_act": False,
          "leak_mail": True, "leak_act": True, "door_mail": False, "door_act": False,
          "hook_on": "", "hook_off": "", "hook_repeat_min": 0,
          "wc_on": True, "wc_host": "192.168.178.50", "wc_pass_set": True, "wc_word": True, "wc_wordname": "ALARM",
          "wc_col_on": "FF0000", "wc_col_off": "00C800", "wc_passes": 3, **{'wc_hum_high_on': '{name}: Luftfeuchte {value} - lüften!', 'wc_hum_high_off': '{name}: Luftfeuchte wieder ok ({value})', 'wc_hum_low_on': '{name}: Luft zu trocken ({value})', 'wc_hum_low_off': '{name}: Luftfeuchte wieder ok ({value})', 'wc_temp_high_on': '{name}: zu warm ({value})', 'wc_temp_high_off': '{name}: Temperatur wieder ok ({value})', 'wc_temp_low_on': '{name}: zu kalt ({value})', 'wc_temp_low_off': '{name}: Temperatur wieder ok ({value})', 'wc_batt_on': '{name}: Batterie schwach ({value})', 'wc_batt_off': '{name}: Batterie ok', 'wc_offline_on': '{name} meldet sich nicht', 'wc_offline_off': '{name} meldet sich wieder', 'wc_leak_on': 'Leck {name}!', 'wc_leak_off': '{name}: trocken - Leck behoben', 'wc_door_on': '{name} offen', 'wc_door_off': '{name} geschlossen'}, "wc_txt": [{"id": "1004", "on": "Leck Waschmaschine", "off": ""}],
          "wc_status": "", "nomail": [], "noact": ["1003"],
          "status": "Noch keine Mail versendet.", "hook_status": "",
          "active": [{"name": "Waschmaschine", "rule": "leak", "what": "WASSER ERKANNT", "since": 1797231900,
                      "mail": "pending", "act": "sent"}]}


def value(s, kind, t):
    base = s["base_t"] if kind == "t" else s["base_h"]
    amp = 1.2 if kind == "t" else 6.0
    return round(base + amp * math.sin(t / 5400) + random.uniform(-0.1, 0.1), 2)


def state():
    global next_id
    now = time.time()
    if pairing["state"] == "running" and now > pairing["until"]:
        if pairing["ok"]:
            sid = f"{next_id:X}"
            next_id += 1
            sensors[sid] = {"name": pairing["name"], "base_t": 20.0, "base_h": 50.0, "battery": 100.0, "online": True}
            pairing.update(state="ok", msg=f"„{pairing['name']}“ ist eingerichtet. Erste Messwerte folgen gleich.")
        else:
            pairing.update(state="failed", msg="Bluetooth-Verbindung fehlgeschlagen (CHIP Error 0x00000032: Timeout). "
                                               "Code richtig? Sensor im Pairing-Modus?")
    elif pairing["state"] == "running" and now > pairing["until"] - 4:
        pairing["msg"] = "Verbunden – Sensor wird ins Thread-Netz aufgenommen …"
    return {
        "uptime_s": int(now - START) + 7200,
        "thread": {"ready": True, "role": "leader", "name": "TimmerflotteESP", "channel": 15, "panid": "0x3A7C"},
        "pairing": {"state": pairing["state"], "msg": pairing["msg"]},
        "sensors": [sensor_json(sid, s, now) for sid, s in sensors.items()],
    }


def sensor_json(sid, s, now):
    t = s.get("type", "climate")
    o = {"id": sid, "name": s["name"], "type": t, "radio": s.get("radio", "thread"), "outdoor": s.get("outdoor", False), "battery": s["battery"], "rssi": {"1001": -61, "1002": -78, "1003": -88}.get(sid, s.get("rssi")), "age_s": random.randint(5, 200),
         "status": "active" if s["online"] else "offline", "temp": None, "hum": None, "state": None}
    if t == "climate":
        o["temp"] = value(s, "t", now)
        o["hum"] = value(s, "h", now)
    else:
        o["state"] = s["state"]
        o["state_age_s"] = 754
    return o


def history(sid, rng="day"):
    s = sensors[sid]
    if "base_t" not in s:  # Tür-/Wassersensor
        return {"interval_s": 300, "t": [], "h": []}
    now = time.time()
    n, step = {"day": (288, 300), "week": (168, 3600), "month": (720, 3600), "year": (366, 86400)}.get(rng, (288, 300))
    t, h = [], []
    for i in range(n):
        ts = now - (n - 1 - i) * step
        gap = 100 < i < 106  # simulierte Funklücke
        t.append(None if gap else value(s, "t", ts))
        h.append(None if gap else value(s, "h", ts))
    return {"interval_s": step, "start": int(now - n * step), "t": t, "h": h}


class Handler(BaseHTTPRequestHandler):
    def send(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        url = urlparse(self.path)
        if url.path == "/":
            self.send(200, INDEX.read_bytes(), "text/html; charset=utf-8")
        elif url.path == "/api/state":
            self.send(200, state())
        elif url.path == "/api/ble":
            now = time.time()
            self.send(200, {"searching": now < ble["until"], "left_s": max(0, ble["until"] - now),
                            "found": [dict({k: v for k, v in d.items() if k != "after"}, known="B1" + d["mac"] in sensors)
                                      for d in BLE_DEVICES if ble["start"] and now - ble["start"] > d["after"]]})
        elif url.path == "/api/order":
            self.send(200, ui_order)
        elif url.path == "/api/online":
            if online["state"] == "checking":
                online.update(state="idle", latest="1.7.0", available=True, checked=int(time.time()),
                              asset="timmerflotte_bridge_v1.7.0.bin", notes="## Neu\n- Online-Update über WLAN")
            elif online["state"] == "downloading":
                online["progress"] = min(100, online["progress"] + 20)
                if online["progress"] >= 100:
                    online["state"] = "done"
            self.send(200, online)
        elif url.path == "/api/version":
            self.send(200, {"version": "1.1.0", "built": "Dec 12 2026 18:40:00", "idf": "v5.4.5",
                            "partition": "ota_0", "ota": True, "reset": "Unterspannung – Netzteil zu schwach",
                            "brownout": False, "brownouts": 0, "uptime_s": 5400, "wifi_tx_dbm": 15,
                            "softstart": 0, "wifi_rssi": -58, "ram_free": 81000, "ram_min": 52000, "psram_free": 900000, "nvs_used_pct": 47, "bootlog": [
                                {"no": 41, "reason": "Unterspannung", "stage": "lief stabil", "up_s": 5400, "usb": True, "current": True},
                                {"no": 40, "reason": "Unterspannung", "stage": "WLAN eingeschaltet", "up_s": 6, "usb": False, "current": False},
                                {"no": 39, "reason": "Unterspannung", "stage": "Funk-Stack gestartet", "up_s": 4, "usb": False, "current": False},
                                {"no": 38, "reason": "Strom eingeschaltet", "stage": "WLAN eingeschaltet", "up_s": 5, "usb": False, "current": False}]})
        elif url.path == "/api/alerts":
            out = dict(alerts)
            out["sensors"] = [{"id": k, "name": v["name"], "type": v.get("type", "climate")} for k, v in sensors.items()]
            self.send(200, out)
        elif url.path == "/api/export.csv":
            rows = "\ufeffZeit;Temperatur (°C);Luftfeuchte (%)\r\n2026-12-03 18:00;21,40;48,20\r\n"
            self.send(200, rows.encode(), "text/csv; charset=utf-8")
        elif url.path == "/api/auth":
            self.send(200, {"set": auth["set"]})
        elif url.path == "/api/events":
            sid = parse_qs(url.query).get("node", [""])[0]
            if sid not in sensors:
                return self.send(404, {"ok": False, "error": "Sensor unbekannt"})
            self.send(200, {"events": mock_events(sid)})
        elif url.path == "/api/history":
            q = parse_qs(url.query)
            sid = q.get("node", [""])[0]
            if sid in sensors:
                self.send(200, history(sid, q.get("range", ["day"])[0]))
            else:
                self.send(404, {"ok": False, "error": "Sensor unbekannt"})
        else:
            self.send(404, {"ok": False, "error": "nicht gefunden"})

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        path = urlparse(self.path).path
        if path == "/api/update":
            data = self.rfile.read(length)
            if len(data) < 100 * 1024:
                return self.send(400, {"ok": False, "error": "Datei hat nicht die Größe einer Bridge-Firmware."})
            return self.send(200, {"ok": True})
        body = json.loads(self.rfile.read(length) or b"{}")
        if path == "/api/alerts":
            if body.get("enabled") and not (body.get("host") and body.get("from") and body.get("to")):
                return self.send(400, {"ok": False, "error": "Zum Aktivieren bitte Server, Absender und Empfänger ausfüllen."})
            pw = body.pop("pass", "")
            body.pop("wc_pass", None)
            alerts.update(body)
            alerts["pass_set"] = alerts["pass_set"] or bool(pw)
            return self.send(200, {"ok": True})
        if path == "/api/ble/search":
            now = time.time()
            ble.update(start=now, until=now + 20) if body.get("on", True) else ble.update(until=0)
            return self.send(200, {"ok": True})
        if path == "/api/ble/add":
            d = next((d for d in BLE_DEVICES if d["mac"] == body.get("mac")), None)
            if not d:
                return self.send(400, {"ok": False, "error": "Sensor nicht in der Liste. Bitte erneut suchen."})
            sensors["B1" + d["mac"]] = {"name": body.get("name") or "Außen", "base_t": d["temp"], "base_h": d["hum"],
                                        "battery": d["battery"], "online": True, "radio": "ble", "rssi": d["rssi"],
                                        "outdoor": body.get("outdoor", d["outdoor"])}
            return self.send(200, {"ok": True})
        if path == "/api/order":
            ui_order.update(sort=body.get("sort", "manual"), order=body.get("order", []))
            return self.send(200, ui_order)
        if path == "/api/online/check":
            online["state"] = "checking"
            return self.send(200, {"ok": True})
        if path == "/api/online/install":
            online.update(state="downloading", progress=0)
            return self.send(200, {"ok": True})
        if path == "/api/alerts/hooktest":
            q = parse_qs(urlparse(self.path).query)
            if q.get("mode", ["0"])[0] == "1":
                n = sensors.get(q.get("node", [""])[0], {"name": "Waschmaschine"})["name"]
                alerts["wc_status"] = f"14.12. 09:40 – Test {'Alarm' if q.get('on',['1'])[0]=='1' else 'Entwarnung'} {n}: OK"
            else:
                alerts["hook_status"] = "14.12. 08:40 – Test Alarm (Waschmaschine): 1 Adresse(n) OK"
            return self.send(200, {"ok": True})
        if path == "/api/alerts/test":
            alerts["status"] = "03.12. 19:58 – gesendet: Testmail der TIMMERFLOTTE-Bridge" if alerts["host"] else \
                "03.12. 19:58 – FEHLER: Server, Absender und Empfänger müssen ausgefüllt sein."
            return self.send(200, {"ok": True})
        if path == "/api/password":
            if len(body.get("password", "")) < 6 or not body.get("user"):
                return self.send(400, {"ok": False, "error": "Benutzername ohne ':' und Passwort mit 6–64 Zeichen angeben."})
            auth["set"] = True
            return self.send(200, {"ok": True})
        if path == "/api/pair/cancel":
            if pairing["state"] == "running":
                pairing.update(state="failed", msg="Abgebrochen.")
            return self.send(200, {"ok": True})
        if path == "/api/pair":
            code = "".join(c for c in body.get("code", "") if c.isalnum() or c in ":.-")
            digits = "".join(c for c in code if c.isdigit())
            if not (code.upper().startswith("MT:") or len(digits) in (11, 21)):
                return self.send(400, {"ok": False, "error": "Ungültiger Code. Erwartet: 11-stelliger Zahlencode "
                                                             "oder QR-Inhalt „MT:…“."})
            if pairing["state"] == "running":
                return self.send(400, {"ok": False, "error": "Es läuft bereits ein Pairing."})
            pairing.update(state="running", msg="Suche Sensor per Bluetooth …", until=time.time() + 20,
                           name=body.get("name") or f"Sensor {len(sensors) + 1}", ok=digits != "0" * 11)
            return self.send(200, {"ok": True})
        sid = body.get("node", "")
        if sid not in sensors:
            return self.send(404, {"ok": False, "error": "Sensor unbekannt"})
        if path == "/api/rename":
            sensors[sid]["name"] = body.get("name", sensors[sid]["name"])[:23]
        elif path == "/api/outdoor":
            sensors[sid]["outdoor"] = bool(body.get("outdoor"))
        elif path == "/api/remove":
            del sensors[sid]
        else:
            return self.send(404, {"ok": False, "error": "nicht gefunden"})
        self.send(200, {"ok": True})

    def log_message(self, *args):
        pass


if __name__ == "__main__":
    print("Mock-Bridge: http://localhost:8000")
    ThreadingHTTPServer(("0.0.0.0", 8000), Handler).serve_forever()
