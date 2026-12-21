"""Every spoken navigation prompt, as whole sentences (natural intonation, no glueing of words).

id = file name on the unit (voice/<id>.mp3). The shell picks the id from distance step + maneuver.
"""

DIST = [  # (id part, spoken)
    ("100m", "In 100 Metern"), ("200m", "In 200 Metern"), ("300m", "In 300 Metern"),
    ("400m", "In 400 Metern"), ("500m", "In 500 Metern"), ("800m", "In 800 Metern"),
    ("1km", "In einem Kilometer"), ("2km", "In 2 Kilometern"),
]

ORD = ["erste", "zweite", "dritte", "vierte", "fünfte", "sechste"]

# maneuver id (MAN_* in src/map.h, lower case) -> (after a distance, said "now")
ACT = {
    "left":        ("links abbiegen.", "Jetzt links abbiegen."),
    "right":       ("rechts abbiegen.", "Jetzt rechts abbiegen."),
    "slight_left": ("leicht links halten.", "Jetzt leicht links."),
    "slight_right": ("leicht rechts halten.", "Jetzt leicht rechts."),
    "sharp_left":  ("scharf links abbiegen.", "Jetzt scharf links."),
    "sharp_right": ("scharf rechts abbiegen.", "Jetzt scharf rechts."),
    "keep_left":   ("links halten.", "Jetzt links halten."),
    "keep_right":  ("rechts halten.", "Jetzt rechts halten."),
    "exit_left":   ("die Ausfahrt links nehmen.", "Jetzt die Ausfahrt links nehmen."),
    "exit_right":  ("die Ausfahrt rechts nehmen.", "Jetzt die Ausfahrt rechts nehmen."),
    "uturn":       ("bitte wenden.", "Bitte jetzt wenden."),
    "straight":    ("geradeaus weiterfahren.", "Geradeaus weiterfahren."),
    "arrive":      ("erreichen Sie Ihr Ziel.", "Sie haben Ihr Ziel erreicht."),
}
for k, o in enumerate(ORD, 1):
    ACT[f"round{k}"] = (f"im Kreisverkehr die {o} Ausfahrt nehmen.",
                        f"Jetzt im Kreisverkehr die {o} Ausfahrt nehmen.")

MISC = [
    ("start", "Route berechnet. Gute Fahrt!"),
    ("recalc", "Die Route wird neu berechnet."),
    ("follow", "Folgen Sie dem Straßenverlauf."),
    ("arrive_left", "Das Ziel befindet sich auf der linken Seite."),
    ("arrive_right", "Das Ziel befindet sich auf der rechten Seite."),
    ("gps_lost", "Das GPS-Signal ist verloren gegangen."),
    ("gps_back", "GPS-Signal wieder da."),
    ("end", "Navigation beendet."),
    ("then", "Danach"),
]


# Added later, kept at the end so the earlier blocks (1-12) stay as recorded.
# Variants with _1, _2 ...: the shell picks one at random.
EXTRA = [
    ("start_1", "Los geht's! Ich bring dich sicher ans Ziel."),
    ("start_2", "Alles klar, Route steht. Lehn dich zurück."),
    ("start_3", "Anschnallen, Musik an, wir fahren los!"),
    ("start_4", "Ziel gesetzt. Ab geht die Fahrt!"),
    ("start_5", "Navigation läuft. Gute Fahrt und viel Spaß!"),
    ("arrive_1", "Geschafft! Du bist angekommen."),
    ("arrive_2", "Ziel erreicht. Schön, dass du da bist!"),
    ("arrive_3", "Da wären wir. Danke fürs Mitfahren!"),
    ("end_1", "Navigation beendet. Bis zum nächsten Mal!"),
    ("end_2", "Alles klar, ich bin dann mal leise."),
    ("hello_1", "Hallo! Schön, dass du da bist."),
    ("hello_2", "Servus! Wohin geht's heute?"),
    ("bye_1", "Tschüss und bis bald!"),
    ("traffic_jam", "Achtung, Stau auf der Strecke."),
    ("traffic_jam_end", "Achtung, Stauende! Bitte vorsichtig fahren."),
    ("accident", "Achtung, Unfall auf der Strecke."),
    ("construction", "Achtung, Baustelle voraus."),
    ("danger", "Achtung, Gefahrenstelle voraus."),
    ("obstacle", "Achtung, Gegenstände auf der Fahrbahn."),
    ("wrong_way", "Achtung, Falschfahrer gemeldet! Bitte äußerst rechts fahren."),
    ("weather", "Achtung, Glätte möglich. Bitte vorsichtig fahren."),
    ("limit_30", "Achtung, hier gilt Tempo 30."),
    ("limit_50", "Achtung, hier gilt Tempo 50."),
    ("limit_70", "Achtung, hier gilt Tempo 70."),
    ("limit_100", "Achtung, hier gilt Tempo 100."),
    ("limit_120", "Achtung, hier gilt Tempo 120."),
    ("too_fast", "Du bist etwas zu schnell unterwegs."),
    ("break", "Du fährst schon lange. Wie wär's mit einer kleinen Pause?"),
    ("tank_low", "Der Tank wird langsam leer. Zeit zum Tanken."),
    ("detour", "Ich habe eine schnellere Route gefunden."),
    # speed cameras: only with the warning switched on (Settings), off by default
    ("cam_500", "Achtung, in 500 Metern steht ein Blitzer."),
    ("cam_200", "Achtung, Blitzer in 200 Metern."),
    ("cam_now", "Achtung, Blitzer!"),
    ("cam_30", "Achtung, Blitzer. Erlaubt sind 30."),
    ("cam_50", "Achtung, Blitzer. Erlaubt sind 50."),
    ("cam_60", "Achtung, Blitzer. Erlaubt sind 60."),
    ("cam_70", "Achtung, Blitzer. Erlaubt sind 70."),
    ("cam_80", "Achtung, Blitzer. Erlaubt sind 80."),
    ("cam_100", "Achtung, Blitzer. Erlaubt sind 100."),
    ("cam_120", "Achtung, Blitzer. Erlaubt sind 120."),
    ("cam_on", "Blitzerwarnung ist an."),
    ("stop_reached", "Zwischenziel erreicht. Weiter geht's zum Ziel."),
    ("alt_faster", "Es gibt eine schnellere Route."),
    ("cam_off", "Blitzerwarnung ist aus."),
    ("limit_60", "Achtung, hier gilt Tempo 60."),
    ("limit_80", "Achtung, hier gilt Tempo 80."),
    ("then", "Danach"),
    # 2026-12-21: without them the shell says the general prompt (danger, cam_now)
    ("closed", "Achtung, Straße voraus gesperrt."),
    ("breakdown", "Achtung, Pannenfahrzeug auf der Strecke."),
    ("cam_mobile", "Achtung, mobiler Blitzer gemeldet!"),
    ("cam_10", "Achtung, Blitzer. Erlaubt sind 10."),
    ("cam_20", "Achtung, Blitzer. Erlaubt sind 20."),
    ("cam_40", "Achtung, Blitzer. Erlaubt sind 40."),
    ("cam_90", "Achtung, Blitzer. Erlaubt sind 90."),
    ("cam_110", "Achtung, Blitzer. Erlaubt sind 110."),
    ("cam_130", "Achtung, Blitzer. Erlaubt sind 130."),
    # said right before a warning
    ("d_200m", "In 200 Metern."), ("d_300m", "In 300 Metern."), ("d_500m", "In 500 Metern."),
    ("d_800m", "In 800 Metern."), ("d_1km", "In einem Kilometer."), ("d_2km", "In 2 Kilometern."),
]

# Hand recordings of 2026-12: every block had another pitch (medians 135 to 262 Hz), and 28 prompts are the Mac's voice. So
# the whole set is recorded again with ONE voice: blocks N1.. of 16. N1 and N2 are those that are the Mac's or missing;
# the rest is every other prompt the shell really says (no "straight", no 2 km for turns, no tempo limits ...).
RECORD = [
    "cam_now", "cam_mobile", "cam_10", "cam_20", "cam_30", "cam_40", "cam_50", "cam_60", "cam_70", "cam_80", "cam_90",
    "cam_100", "cam_110", "cam_120", "cam_130", "cam_on", "cam_off",
    "closed", "breakdown", "stop_reached", "alt_faster",
    "then_left", "then_right", "then_slight_left", "then_slight_right", "then_sharp_left", "then_sharp_right",
    "then_keep_left", "then_keep_right", "then_exit_left", "then_exit_right", "then_uturn",
    # ---- N3 on
    "start_1", "start_2", "start_3", "start_4", "start_5", "recalc", "detour", "arrive_1", "arrive_2", "arrive_3",
    "arrive_left", "arrive_right", "end_1", "end_2", "gps_lost", "gps_back",
    "traffic_jam", "traffic_jam_end", "accident", "construction", "danger", "obstacle", "wrong_way", "weather", "break", "tank_low",
    "d_200m", "d_300m", "d_500m", "d_800m", "d_1km", "d_2km",
]
RECORD += [f"now_{a}" for a in ACT if a not in ("straight", "arrive")]
RECORD += [f"{d}_{a}" for a in ACT if a not in ("straight", "arrive") for d, _ in DIST if d != "2km" or a.startswith("exit")]
RECORD += [f"{d}_arrive" for d in ("100m", "200m", "300m", "400m", "500m")]


def phrases():
    out = []
    for a, (after, now) in ACT.items():
        for d, ds in DIST:
            out.append((f"{d}_{a}", f"{ds} {after}"))
        out.append((f"now_{a}", now))
        if a not in ("arrive", "straight") and not a.startswith("round"):
            out.append((f"then_{a}", f"Danach gleich {after}"))     # right after "now": the one close behind
    out += MISC + EXTRA
    return out


if __name__ == "__main__":
    p = phrases()
    for i, t in p:
        print(f"{i}\t{t}")
    print(len(p), "phrases")
