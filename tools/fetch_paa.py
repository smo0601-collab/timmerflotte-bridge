#!/usr/bin/env python3
"""
Lädt die offiziellen Matter-PAA-Root-Zertifikate aus dem CSA Distributed Compliance Ledger (DCL)
und legt sie als DER-Dateien in ./paa_cert ab. Beim nächsten "idf.py flash" landen sie in der
SPIFFS-Partition "paa_cert", aus der der Controller beim Pairing die Herkunft des Sensors prüft
(Geräte-Attestierung). Ohne diese Zertifikate lehnt der Controller echte Geräte wie TIMMERFLOTTE ab.

    python3 tools/fetch_paa.py                 # alle PAAs (empfohlen, ca. 100-200 KB)
    python3 tools/fetch_paa.py --vid 0x117C    # nur IKEA + herstellerübergreifende PAAs

Nur Python-Standardbibliothek nötig.
"""
import argparse
import base64
import json
import re
import ssl
import sys
import urllib.request
from pathlib import Path

DCL = "https://on.dcl.csa-iot.org"
OUT = Path(__file__).resolve().parent.parent / "paa_cert"
PARTITION_BYTES = 256 * 1024  # muss zu partitions.csv passen


def get(path):
    req = urllib.request.Request(DCL + path, headers={"Accept": "application/json"})
    with urllib.request.urlopen(req, timeout=30, context=ssl.create_default_context()) as r:
        return json.load(r)


def pem_to_der(pem):
    b64 = re.sub(r"-----[A-Z ]+-----|\s", "", pem)
    return base64.b64decode(b64)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vid", type=lambda s: int(s, 0), help="nur PAAs dieses Herstellers (+ ohne VID)")
    args = ap.parse_args()

    roots = get("/dcl/pki/root-certificates")["approvedRootCertificates"]["certs"]
    print(f"{len(roots)} Root-Zertifikate im DCL gefunden")

    OUT.mkdir(exist_ok=True)
    for old in OUT.glob("paa_*.der"):
        old.unlink()

    total, count = 0, 0
    for i, root in enumerate(roots):
        try:
            entry = get(f"/dcl/pki/certificates/{root['subject']}/{root['subjectKeyId']}")
            cert = entry["approvedCertificates"]["certs"][0]
        except Exception as e:  # einzelne Einträge können fehlen
            print(f"  übersprungen ({e})")
            continue
        vid = cert.get("vid") or 0
        if args.vid is not None and vid not in (0, args.vid):
            continue
        der = pem_to_der(cert["pemCert"])
        if len(der) > 600:  # kMaxDERCertLength im Controller
            continue
        (OUT / f"paa_{i:03d}.der").write_bytes(der)
        total += len(der)
        count += 1
        print(f"  paa_{i:03d}.der  VID 0x{vid:04X}  {cert.get('subjectAsText', '')[:70]}")

    print(f"\n{count} Zertifikate, {total / 1024:.0f} KB -> {OUT}")
    if total > PARTITION_BYTES * 0.7:
        print("WARNUNG: knapp an der Partitionsgröße – ggf. --vid 0x117C verwenden.", file=sys.stderr)


if __name__ == "__main__":
    main()
