// ============================================================================
//  Gehäuse für das "ESP Thread Border Router / Zigbee Gateway V1.2"-Board
//  (ESP32-S3-WROOM-1 + ESP32-H2-MINI-1) – TIMMERFLOTTE-Bridge
//
//  - Lichtabschirmung: geschlossener Schacht über der roten Power-LED
//  - Lüftung nur im Deckel (schnell druckbar, keine Brücken in den Wänden)
//  - Wandmontage (Standard): Schlüsselloch in der Rückwand – EINE Schraube in die
//    Wand, Gehäuse einhängen und nach unten schieben. Kein Öffnen nötig.
//    Kaminlüftung: Schlitze unten und oben.
//  - Alternativ IKEA SKÅDIS: 2 Haken (Lochabstand 40 mm), mount = "skadis"
//  - USB-C (S3 und H2) ausgespart
//
//  Platine gemessen: 51,5 x 51 mm, Antennen 6,3 (S3) und 5,3 mm (H2).
//  Die Platine liegt mit 0,25 mm Spiel an allen Seiten an (Wände + Schraubdome).
//  Koordinaten "Board-Rahmen": Ursprung = Platinenecke unten links, wenn die
//  Platine so liegt wie auf dem Foto (USB-Buchsen rechts, H2 oben links).
//
//  - Standfuß (part = "foot"): Das Wand-Gehäuse wird unverändert von oben eingeschoben
//
//  part = "base" | "lid" | "foot" | "stand" | "preview" | "testframe" | "back"
// ============================================================================

part = "preview";

/* [Montage] */
mount = "wall";        // "wall" = Schlüsselloch für eine Wandschraube, "skadis" = IKEA-SKÅDIS-Haken
usb_down = true;       // true: USB-Buchsen zeigen nach unten (Kabel hängt), false: zur Seite

/* [Schlüsselloch] Schraube 3,5–4 mm, Kopf bis 8 mm (Linsen-/Senkkopf) + 5-mm-Dübel */
kh_plate = 3.8;          // zusätzliche Rückwand (darin liegt die Kopftasche)
kh_lip = 1.6;            // Steg, auf dem der Schraubenkopf hängt
kh_pocket = 3.0;         // Tiefe der Kopftasche (reicht 0,8 mm in den Boden)
kh_head = 8.6;           // Einführloch / Taschenbreite
kh_shank = 4.1;          // Schlitzbreite
kh_slide = 8;            // Weg vom Einführloch bis zur Endlage
kh_top = 12;             // Endlage der Schraube: so weit unter der Oberkante

/* [Platine (Board-Rahmen, mm)] */
pcb_x = 51.5;          // gemessen: Stiftleiste -> USB-Kante
pcb_y = 51.0;          // gemessen: S3-Seite -> H2-Seite
pcb_t = 1.6;
under = 3.5;           // Pins der Stiftleisten unter der Platine
over  = 9.5;           // Stiftleisten (höchstes Bauteil) über der Platine
ant_h2 = 5.3;          // gemessen
ant_s3 = 6.3;          // gemessen
usb_over = 0.0;        // USB-Buchsen bündig (ragen in die Ausschnitte)

usb1_y = 32.4;         // Mitte USB1 (H2)  ab Unterkante
usb2_y = 13.8;         // Mitte USB2 (S3)  ab Unterkante
led   = [16.0, 32.0];  // rote Power-LED
buttons = [];          // keine Tasterlöcher (Flashen geht per USB, Reset = Stecker ziehen)
// Andrückzapfen: [x, y, Bauteilhöhe darunter]
pegs = [[9.5, 45.2, 2.4],      // auf H2-Modul
        [16.8, 6.6, 3.1],      // auf S3-Modul
        [48.5, 48.5, 0]];      // freie Platinenecke
// Auflagen unter der Platine: [x, y, b, h] (frei von Lötpins)
supports = [[pcb_x - 5, 0, 5, 5], [pcb_x - 5, pcb_y - 5, 5, 5], [0, pcb_y - 5, 5, 5], [10, 0, 6, 4]];

/* [Gehäuse] */
wall = 1.6;          // 4 Linien à 0,4 mm
floor_t = 1.6;
clr = 0.25;           // Spiel rundum: Platine sitzt stramm
lid_t = 1.6;
lip_h = 2.5;
lip_w = 1.2;
fit = 0.25;
usb_cut = [15, 8];       // Öffnung für USB-C-Stecker (Breite, Höhe)
button_d = 4.0;
led_shield_in = 6.4;         // Innenmaß des Lichtschachts
led_shield_wall = 1.2;
led_gap = 1.2;               // Abstand Schacht-Unterkante zur Platine

/* [Schrauben M3 Zylinderkopf] */
screw_hole = 3.3;     // Durchgang im Deckel
screw_pilot = 2.6;    // Kernloch im Dom (M3 schneidet selbst ins PLA)
// Schraubdome im Board-Rahmen: [x-Mitte, y von, y bis] – außerhalb der Platine, neben den Antennen
bosses = [[2.9, -ant_s3 - 0.3 - clr, -clr], [48.5, -ant_s3 - 0.3 - clr, -clr],
          [20.5, pcb_y + clr, pcb_y + ant_h2 + 0.3 + clr], [48.5, pcb_y + clr, pcb_y + ant_h2 + 0.3 + clr]];
boss_w = 5.8;

/* [SKÅDIS] */
skadis_board = 5.0;
skadis_pitch = 40;
hook_w = 4.4;
hook_stem_h = 4.5;
hook_lip_len = 9.5;
hook_lip_t = 2.2;

/* [Standfuß] nur für mount = "wall" */
foot_gap = 42;         // Platz unter dem Gehäuse für USB-Stecker + Kabelbogen (Winkelstecker: 22 genügt)
foot_tilt = 12;        // Neigung nach hinten
foot_wall = 4;         // Seitenwangen
foot_back = 3.2;       // Rückwand
foot_rail = 25;        // so hoch umfasst der Fuß das Gehäuse (endet unter den Antennen)
foot_clr = 0.35;       // Spiel zum Gehäuse
foot_lip = 1.6;        // vordere Haltekante, passt neben die Schraubenköpfe
foot_rib = [9, 44, 4];        // Streben: Breite unten, Höhe, Dicke
foot_plate = [100, 88, 4];   // Bodenplatte: Breite, Tiefe, Dicke
foot_front = 48;       // Bodenplatte reicht so weit vor die Gehäuse-Unterkante
foot_pad_d = 10.6;     // Mulden für Gummifüße (Klebepunkte 10 mm)
cable_d = 4.4;         // Kabelklemme hinten

/* [Lüftung] */
vent_w = 2.0;
vent_pitch = 4.0;
slot_len = 9;
side_vents = true;     // Schlitze in Unter- und Oberseite (Kamineffekt an der Wand)
antenna_vents = true;  // Schlitze in den Seitenwänden vor den Antennen

$fn = 40;

// ------------------------------------------------ Board -> Gehäuse-Rahmen
fp_min = [0, -ant_s3 - 0.3];
fp_max = [pcb_x + usb_over, pcb_y + ant_h2 + 0.3];
function rotp(p) = usb_down ? [p[1], -p[0]] : p;
c1 = rotp(fp_min); c2 = rotp(fp_max);
rmin = [min(c1[0], c2[0]), min(c1[1], c2[1])];
rmax = [max(c1[0], c2[0]), max(c1[1], c2[1])];
in_x = rmax[0] - rmin[0] + 2*clr;
in_y = rmax[1] - rmin[1] + 2*clr;
in_h = under + pcb_t + over;
L = in_x + 2*wall;
W = in_y + 2*wall;
H = floor_t + in_h;
pcb_z = floor_t + under;
top_z = pcb_z + pcb_t;
off = [wall + clr - rmin[0], wall + clr - rmin[1]];
function b2c(p) = rotp(p) + off;                  // Punkt Board -> Gehäuse

module to_case() { translate([off[0], off[1], 0]) rotate([0, 0, usb_down ? -90 : 0]) children(); }

led_c = b2c(led);
usb_c = [b2c([pcb_x, usb1_y]), b2c([pcb_x, usb2_y])];

// ------------------------------------------------------------- Bauteile
module skadis_hook() {
    translate([-hook_w/2, -hook_stem_h, -skadis_board - 0.6]) cube([hook_w, hook_stem_h, skadis_board + 0.61]);
    translate([-hook_w/2, -hook_lip_len, -skadis_board - 0.6 - hook_lip_t])
        hull() {
            cube([hook_w, hook_lip_len, hook_lip_t]);
            translate([0, hook_lip_len - 0.1, hook_lip_t]) cube([hook_w, 0.1, 0.01]);
        }
}

function near(p, q, rx, ry) = abs(p[0] - q[0]) < rx && abs(p[1] - q[1]) < ry;
function slot_ok(cx, cy) =
    !near([cx, cy], led_c, vent_w/2 + 6, slot_len/2 + 6) &&
    len([for (b = buttons) if (near([cx, cy], b2c(b), vent_w/2 + button_d/2 + 1.2, slot_len/2 + button_d/2 + 1.2)) 1]) == 0 &&
    len([for (p = pegs) if (near([cx, cy], b2c([p[0], p[1]]), vent_w/2 + 3, slot_len/2 + 3)) 1]) == 0 &&
    len([for (b = bosses) if (near([cx, cy], b2c([b[0], (b[1] + b[2])/2]), vent_w/2 + 4, slot_len/2 + 4)) 1]) == 0;
function far_from(v, list, d) = len([for (u = list) if (abs(v - u) < d) 1]) == 0;

back_t = mount == "wall" ? kh_plate : 0;
// Seitenwand-Schlitze: [Wand-x, y von, y bis] – Antennenbereich der Module im Gehäuse-Rahmen
function ant_vent_ranges() = let(
    s3a = b2c([8.5, -ant_s3]), s3b = b2c([26.5, -ant_s3]),
    h2a = b2c([2.8, pcb_y + ant_h2]), h2b = b2c([16.0, pcb_y + ant_h2]))
    [[0, min(s3a[1], s3b[1]), max(s3a[1], s3b[1])],
     [L - wall, min(h2a[1], h2b[1]), max(h2a[1], h2b[1])]];
kh_x = L/2;
kh_y_end = W - kh_top;          // Schraube in Endlage
kh_y_in = kh_y_end - kh_slide;  // Einführloch

// Lüftungsschlitze in der Unter- (y = 0) und Oberseite (y = W): frei von USB und Schraubdomen
function side_slot_ok(x, wy) =
    (wy > 0 || len([for (u = usb_c) if (abs(x - u[0]) < usb_cut[0]/2 + 2.2) 1]) == 0) &&
    len([for (b = bosses) let(c = b2c([b[0], (b[1] + b[2])/2])) if (abs(x - c[0]) < boss_w/2 + 2.2 && abs(wy - c[1]) < 8) 1]) == 0;

module base() {
    if (mount == "wall") {
        difference() {
            union() {
                cube([L, W, back_t + 0.01]);
                translate([0, 0, back_t]) base_box();
            }
            keyhole();
        }
    } else {
        base_box();
    }
}

module slot2d(d, y0, y1) { hull() { translate([kh_x, y0]) circle(d = d); translate([kh_x, y1]) circle(d = d); } }

module keyhole() {
    // Einführloch durch Steg bis in die Tasche
    translate([kh_x, kh_y_in, -1]) cylinder(d = kh_head, h = kh_lip + kh_pocket + 1);
    // Schlitz im Steg
    translate([0, 0, -1]) linear_extrude(kh_lip + 1.01) slot2d(kh_shank, kh_y_in, kh_y_end);
    // Kopftasche
    translate([0, 0, kh_lip]) linear_extrude(kh_pocket) slot2d(kh_head, kh_y_in, kh_y_end);
}

module base_box() {
    difference() {
        union() {
            cube([L, W, H]);
        }
        translate([wall, wall, floor_t]) cube([in_x, in_y, in_h + 1]);
        // Lüftung oben und unten (senkrechte Schlitze, beim liegenden Druck nur 2-mm-Brücken)
        if (side_vents)
            for (wy = [0, W - wall], x = [wall + 3 : vent_pitch : L - wall - 3 - vent_w])
                if (side_slot_ok(x + vent_w/2, wy))
                    translate([x, wy - 0.5, floor_t + 2]) cube([vent_w, wall + 1, H - floor_t - 4.5]);
        // Schlitze in den Seitenwänden vor den Antennen (S3 links, H2 rechts)
        if (antenna_vents)
            for (av = ant_vent_ranges())
                for (y = [av[1] + 1 : vent_pitch : av[2] - 1 - vent_w])
                    translate([av[0] - 0.5, y, floor_t + 2]) cube([wall + 1, vent_w, H - floor_t - 4.5]);
        // USB-Ausschnitte (Board-Rahmen: rechts aus der Platine heraus)
        to_case() for (uy = [usb1_y, usb2_y])
            translate([pcb_x - 2, uy - usb_cut[0]/2, top_z + 1.6 - usb_cut[1]/2]) cube([wall + clr + usb_over + 6, usb_cut[0], usb_cut[1]]);
    }
    // Schraubdome (zugleich seitliche Anschläge für die Platine)
    to_case() for (b = bosses)
        difference() {
            translate([b[0] - boss_w/2, b[1], floor_t - 0.01]) cube([boss_w, b[2] - b[1], H - floor_t + 0.01]);
            translate([b[0], (b[1] + b[2])/2, H - 10]) cylinder(d = screw_pilot, h = 11);
        }
    // Auflagen unter der Platine
    to_case() for (s = supports) translate([s[0], s[1], floor_t - 0.01]) cube([s[2], s[3], under + 0.01]);
    if (mount != "wall") {
        // SKÅDIS-Haken (bündig mit der Oberkante)
        for (dx = [-skadis_pitch/2, skadis_pitch/2]) translate([L/2 + dx, W, 0]) skadis_hook();
    }
}

module wall_cut() {}

module lid_assembled() {
    difference() {
        union() {
            translate([0, 0, H]) cube([L, W, lid_t]);
            // Andrückzapfen
            to_case() for (p = pegs) translate([p[0] - 1.75, p[1] - 1.75, top_z + p[2] + 0.2]) cube([3.5, 3.5, H - top_z - p[2]]);
            // Lichtschacht über der LED (oben geschlossen)
            to_case() translate([led[0], led[1], top_z + led_gap])
                difference() {
                    s = led_shield_in + 2*led_shield_wall;
                    translate([-s/2, -s/2, 0]) cube([s, s, H - top_z - led_gap + 0.01]);
                    translate([-led_shield_in/2, -led_shield_in/2, -1]) cube([led_shield_in, led_shield_in, H - top_z - led_gap + 1]);
                }
        }
        // Lüftung: Raster kurzer Schlitze, frei um LED, Taster und Zapfen
        for (x = [wall + 4 : vent_pitch : L - wall - 4 - vent_w], y = [wall + 4 : slot_len + 2.5 : W - 7 - slot_len])
            if (slot_ok(x + vent_w/2, y + slot_len/2))
                translate([x, y, H - 1]) cube([vent_w, slot_len, lid_t + 2]);
        // Schraublöcher
        to_case() for (b = bosses) translate([b[0], (b[1] + b[2])/2, H - 1]) cylinder(d = screw_hole, h = lid_t + 2);
        // Tasterlöcher
        to_case() for (b = buttons) translate([b[0], b[1], top_z]) cylinder(d = button_d, h = H);
        // Beschriftung + Pfeil (zeigt nach oben; USB-Kabel unten)
        translate([L/2 - 4, W - 4.5, H + lid_t - 0.6]) linear_extrude(1)
            text("TIMMERFLOTTE", size = 3, halign = "center", valign = "center", font = "Liberation Sans:style=Bold");
        translate([L/2 + 17, W - 4.5, H + lid_t - 0.6]) linear_extrude(1)
            polygon([[-2, -1.6], [2, -1.6], [0, 1.8]]);
    }
}

module lid_print() { translate([0, W, H + lid_t]) rotate([180, 0, 0]) lid_assembled(); }

module pcb_dummy() {
    to_case() {
        color("DarkSlateGray") translate([0, 0, pcb_z]) cube([pcb_x, pcb_y, pcb_t]);
        color("Silver") translate([2.8, pcb_y + ant_h2 - 16.6, top_z]) cube([13.2, 16.6, 2.4]);  // H2
        color("Silver") translate([8.5, -ant_s3, top_z]) cube([18, 25.5, 3.1]);               // S3
        color("Black") translate([0.7, 0.7, top_z]) cube([6.0, 33.9, over - 1]);              // Stiftleiste J4
        color("Black") translate([17.4, 39.6, top_z]) cube([11.7, 4.7, over - 1]);            // Stiftleiste J5
        color("Gold") for (uy = [usb1_y, usb2_y]) translate([pcb_x - 7.3 + usb_over, uy - 4.5, top_z]) cube([7.3, 9, 3.2]);
        color("Red") translate([led[0] - 0.8, led[1] - 0.4, top_z]) cube([1.6, 0.8, 0.6]);
    }
}

// ------------------------------------------------------------- Standfuß
case_d = back_t + H + lid_t;     // Gehäusetiefe mit Deckel

// Gehäuse-Rahmen (x Breite, y Höhe, z nach vorn) -> stehend, nach hinten geneigt
module stand_pose() { translate([0, 0, foot_plate[2] + foot_gap]) rotate([90 - foot_tilt, 0, 0]) children(); }

module foot_half() {             // linke Wange, im Gehäuse-Rahmen
    z0 = -foot_clr - foot_back;
    dz = case_d + 2*foot_clr + foot_back + 2.4;
    down = foot_gap + 20;
    // Wange
    translate([-foot_clr - foot_wall, -down, z0]) cube([foot_wall, down + foot_rail, dz]);
    // Streben außen: in der Neigung der Wange, bündig mit ihrer Vorder- und Hinterkante
    for (z = [z0, z0 + dz - foot_rib[2]]) {
        yb = -(foot_gap + z*sin(foot_tilt))/cos(foot_tilt);   // Oberkante der Bodenplatte an dieser Stelle
        k = foot_rib[0]/foot_rib[1];
        translate([-foot_clr - foot_wall, 0, z]) linear_extrude(foot_rib[2])
            polygon([[0.5, yb + foot_rib[1]], [0, yb + foot_rib[1]], [-foot_rib[0] - 6*k, yb - 6], [0.5, yb - 6]]);
    }
    // Auflage unter der Gehäuse-Ecke, unten 45 Grad angeschrägt (druckt ohne Stützen)
    hull() {
        translate([-foot_clr - 0.01, -3, z0]) cube([foot_clr + 8, 3, dz]);
        translate([-foot_clr - 0.01, -12, z0]) cube([0.01, 12, dz]);
    }
    // vordere Haltekante
    translate([-foot_clr - 0.01, -0.01, case_d + foot_clr]) cube([foot_clr + foot_lip, foot_rail, 2.4]);
}

module rounded_plate(s, r) { linear_extrude(s[2]) offset(r) offset(-r) square([s[0], s[1]]); }

module foot() {
    px = (L - foot_plate[0])/2;
    top = foot_plate[2];
    difference() {
        union() {
            translate([px, -foot_front, 0]) rounded_plate(foot_plate, 10);
            intersection() {
                translate([-50, -100, 0.5]) cube([L + 100, 200, 200]);
                union() {
                    stand_pose() {
                        foot_half();
                        translate([L, 0, 0]) mirror([1, 0, 0]) foot_half();
                        // Rückwand
                        translate([-foot_clr - 1, -foot_gap - 20, -foot_clr - foot_back])
                            cube([L + 2*foot_clr + 2, foot_gap + 20 + foot_rail, foot_back]);
                    }
                }
            }
            // Kabelklemme hinten: Zug am Kabel geht in den Fuß, nicht in die Buchse
            translate([L/2 - 8, foot_plate[1] - foot_front - 12, top - 0.01]) cube([16, 7, 9]);
        }
        // Kabeldurchlass in der Rückwand (Spitzdach, ohne Stützen druckbar)
        translate([L/2, -20, top]) rotate([90, 0, 180]) linear_extrude(35)
            polygon([[-17, 0], [17, 0], [17, 20], [2, 35], [-2, 35], [-17, 20]]);
        // Klemmnut
        translate([L/2, 0, top + 1 + cable_d/2]) rotate([-90, 0, 0]) cylinder(d = cable_d, h = 60);
        translate([L/2 - cable_d*0.41, 20, top + 1 + cable_d/2]) cube([cable_d*0.82, 40, 20]);
        // Mulden für Gummifüße
        for (x = [px + 11, px + foot_plate[0] - 11], y = [-foot_front + 11, foot_plate[1] - foot_front - 11])
            translate([x, y, -1]) cylinder(d = foot_pad_d, h = 2);
    }
}

// Gehäuse mit Deckel und Schraubenköpfen (M3 Zylinderkopf)
module closed_case() {
    base_final();
    translate([0, 0, back_t]) {
        lid_assembled();
        to_case() for (b = bosses) translate([b[0], (b[1] + b[2])/2, H + lid_t - 0.01]) cylinder(d = 5.5, h = 3);
    }
}

// ---------------------------------------------------------------- Ausgabe
module base_final() { difference() { base(); wall_cut(); } }

if (part == "base") {
    if (mount == "wall") base_final();                              // liegend, Rückseite aufs Bett
    else translate([0, 0, W]) rotate([-90, 0, 0]) base_final();     // auf der Oberseite stehend (Haken)
} else if (part == "lid") {
    lid_print();
} else if (part == "foot") {
    foot();
} else if (part == "closed") {
    stand_pose() closed_case();
} else if (part == "stand") {
    color("Orange") foot();
    color("SteelBlue") stand_pose() closed_case();
} else if (part == "testframe") {
    // 10-Minuten-Passprobe: Boden + niedriger Rahmen, Platine einlegen
    intersection() { base_box(); translate([-1, -1, 0]) cube([L + 2, W + 2, floor_t + 3]); }
} else if (part == "check") {
    color("SteelBlue") base_final();
    translate([0, 0, back_t]) pcb_dummy();
} else if (part == "back") {
    color("SteelBlue") base_final();
} else {
    color("SteelBlue") base_final();
    translate([0, 0, back_t]) pcb_dummy();
    color("Gainsboro", 0.55) translate([0, 0, 14 + back_t]) lid_assembled();
}
