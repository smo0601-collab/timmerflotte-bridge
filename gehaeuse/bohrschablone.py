#!/usr/bin/env python3
"""Bohrschablone 1:1 (A4) für die Wandmontage des TIMMERFLOTTE-Bridge-Gehäuses.

Maße kommen aus OpenSCAD (Werte unten bei Änderungen am Gehäuse anpassen):
  L x W   Außenmaß des Gehäuses (Ansicht von vorn, USB-Buchsen unten)
  HOLES   Mitte der Wandschrauben, gemessen von der linken unteren Gehäuseecke
"""
import sys

import cairocffi as cairo

L, W = 66.9, 55.2
HOLES = [(18.45, 41.35), (52.45, 41.35)]
USB = [22.25, 40.85]  # Mitte der USB-Buchsen (Unterseite)

MM = 72 / 25.4  # PDF-Punkte pro mm
PW, PH = 210, 297


def main(out):
    surf = cairo.PDFSurface(out, PW * MM, PH * MM)
    c = cairo.Context(surf)
    c.scale(MM, MM)
    c.select_font_face("DejaVu Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_NORMAL)

    def text(x, y, s, size=4.2, bold=False, center=False):
        c.select_font_face("DejaVu Sans", cairo.FONT_SLANT_NORMAL,
                           cairo.FONT_WEIGHT_BOLD if bold else cairo.FONT_WEIGHT_NORMAL)
        c.set_font_size(size)
        if center:
            x -= c.text_extents(s)[4] / 2
        c.move_to(x, y)
        c.show_text(s)

    c.set_source_rgb(0, 0, 0)
    text(20, 24, "Bohrschablone TIMMERFLOTTE-Bridge (Wandmontage)", 6, True)
    text(20, 32, "In Originalgröße drucken (100 %, „Tatsächliche Größe“, nicht „An Seite anpassen“).")
    text(20, 38, "Prüfen: Die Linie unten muss genau 100 mm lang sein.")

    # Gehäuse (Ansicht von vorn), oben links bei (ox, oy); y nach unten im PDF
    ox, oy = (PW - L) / 2, 75
    c.set_line_width(0.35)
    c.rectangle(ox, oy, L, W)
    c.stroke()
    # USB-Buchsen (unten)
    c.set_line_width(0.25)
    for ux in USB:
        c.rectangle(ox + ux - 7.5, oy + W - 0.1, 15, 4)
        c.stroke()
    text(ox + L / 2, oy + W + 10, "USB-Kabel unten", 3.6, center=True)

    # Waagerechte Hilfslinie durch die Löcher
    hy = oy + W - HOLES[0][1]
    c.set_dash([2, 1.5])
    c.set_line_width(0.2)
    c.move_to(ox - 25, hy)
    c.line_to(ox + L + 25, hy)
    c.stroke()
    c.set_dash([])
    text(ox + L + 27, hy + 1.4, "waagerecht", 3.2)

    # Bohrkreuze
    for hx, hyy in HOLES:
        x, y = ox + hx, oy + W - hyy
        c.set_line_width(0.3)
        c.move_to(x - 5, y)
        c.line_to(x + 5, y)
        c.move_to(x, y - 5)
        c.line_to(x, y + 5)
        c.stroke()
        c.arc(x, y, 2.5, 0, 6.2832)
        c.stroke()
    # Maß zwischen den Löchern
    d = HOLES[1][0] - HOLES[0][0]
    x1, x2, y = ox + HOLES[0][0], ox + HOLES[1][0], hy - 9
    c.set_line_width(0.2)
    c.move_to(x1, y)
    c.line_to(x2, y)
    c.move_to(x1, y - 1.5)
    c.line_to(x1, y + 1.5)
    c.move_to(x2, y - 1.5)
    c.line_to(x2, y + 1.5)
    c.stroke()
    text((x1 + x2) / 2, y - 1.8, f"{d:.0f} mm", 3.4, center=True)

    # Pfeil OBEN
    ax = ox + L / 2
    c.move_to(ax, oy - 16)
    c.line_to(ax - 4, oy - 10)
    c.line_to(ax + 4, oy - 10)
    c.close_path()
    c.fill()
    text(ax, oy - 19, "OBEN", 4.2, True, center=True)

    # Anleitung
    lines = [
        "1. Schablone mit Klebeband an die Wand kleben und mit der Wasserwaage",
        "   an der gestrichelten Linie ausrichten.",
        "2. Durch die Kreuze vorstechen, 5-mm-Löcher bohren, 5-mm-Dübel einsetzen.",
        "   (Holz/Gipskarton mit Holzunterkonstruktion: ohne Dübel, 2-mm-Loch vorbohren.)",
        "3. Platine aus dem Gehäuse nehmen. Unterteil mit 2 Senkkopfschrauben 3,5 x 25–30 mm",
        "   anschrauben – die Köpfe liegen versenkt im Boden.",
        "4. Platine einlegen, Deckel aufsetzen, mit den 4 M3-Schrauben verschließen.",
        f"Löcher: {d:.0f} mm auseinander, {W - HOLES[0][1]:.1f} mm unter der Oberkante, ".replace(".", ",", 1)
        + f"{HOLES[0][0]:.1f} mm von der linken Kante.".replace(".", ",", 1),
    ]
    y = 175
    for s in lines:
        text(20, y, s, 3.6)
        y += 6.2

    # 100-mm-Prüflinie
    c.set_line_width(0.4)
    c.move_to(55, 260)
    c.line_to(155, 260)
    for x in (55, 155):
        c.move_to(x, 257)
        c.line_to(x, 263)
    c.stroke()
    text(105, 268, "100 mm", 3.6, center=True)

    surf.finish()


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "bohrschablone.pdf")
