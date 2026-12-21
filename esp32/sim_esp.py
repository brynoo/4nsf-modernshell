#!/usr/bin/env python3
"""sim_esp - plays the ESP32 live-data modem for ModernShell in the 4nsf-devkit emulator.

The emulator has no free serial port, so ModernShell runs with esp_port=file: it appends its
lines to esp_out.txt and reads esp_in.txt. This script fetches esp_out.txt through the devkit's
deploy agent, answers every request with made-up data (protocol: docs/architecture.md) and pushes
the answers as esp_in.txt. Run from the devkit root:

    ../../shell/esp32/sim_esp.py [--once] [--offline]
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time

APP = r"\My Flash Disk\Apps\ModernShell"
HERE = os.path.dirname(os.path.abspath(__file__))


def deploy(*args):
    return subprocess.run([".venv/bin/python", "emulator/deploy.py", *args],
                          capture_output=True, text=True)


def checksum(body):
    c = 0
    for b in body.encode("utf-8"):
        c ^= b
    return c


def esc(text):
    return (text.replace("%", "%25").replace(",", "%2C").replace("*", "%2A")
            .replace("$", "%24").replace("\n", "%0A"))


def line(kind, *fields):
    body = kind + "".join("," + esc(str(f)) for f in fields)
    return "$%s*%02X\n" % (body, checksum(body))


def parse(raw):
    raw = raw.strip()
    if not raw.startswith("$") or "*" not in raw:
        return None
    body, cs = raw[1:].rsplit("*", 1)
    if int(cs, 16) != checksum(body):
        return None
    f = body.split(",")
    return [x.replace("%2C", ",").replace("%2A", "*").replace("%24", "$").replace("%25", "%") for x in f]


# made-up answers (Bremen, where the test map is)
PLACES = [
    ("Rathaus Bremen", "Am Markt 21, 28195 Bremen", 53.07580, 8.80720),
    ("Hauptbahnhof Bremen", "Bahnhofsplatz 15, 28195 Bremen", 53.08300, 8.81360),
    ("Weserstadion", "Franz-Böhmert-Straße 1, 28205 Bremen", 53.06650, 8.83770),
    ("Universität Bremen", "Bibliothekstraße 1, 28359 Bremen", 53.10660, 8.85230),
]
TRAFFIC = [
    (53.0300, 8.8300, 1, 18, "A1", "Stau zwischen Bremen-Arsten und Brinkum"),
    (53.1100, 8.7100, 2, 0, "A27", "Baustelle, rechter Fahrstreifen gesperrt"),
]
STATIONS = [
    (53.0810, 8.8100, "1.689", "Tankstelle Mitte", 1),
    (53.0700, 8.8300, "1.719", "Autohof Arsten", 1),
    (53.0900, 8.7700, "1.659", "Freie Tankstelle Walle", 0),
]


def answer(f, online):
    out = []
    kind = f[0]
    if kind in ("HELLO", "PING"):
        out.append(line("ESP", "sim-0.1", 1 if online else 0, 1 if online else 0))
        if kind == "HELLO" and online:
            out.append(line("TIME", int(time.time())))
            out.append(line("WX", "4.5", 3, "Bedeckt"))
    elif kind == "POS":
        print("  position", f[1:])
    elif kind == "DEST":
        print("  destination", f[1:])
        if f[1] != "-" and online:
            out += [line("TRF", k + 1, len(TRAFFIC), *t) for k, t in enumerate(TRAFFIC)]
    elif kind == "FIND":
        q = f[2].lower()
        if not online:
            out.append(line("ERR", f[1], "Kein Internet"))
        else:
            hits = [p for p in PLACES if any(w in p[0].lower() + " " + p[1].lower() for w in q.split())]
            if not hits:
                out.append(line("HIT", f[1], 0, 0))
            for k, p in enumerate(hits):
                out.append(line("HIT", f[1], k + 1, len(hits), "%.5f" % p[2], "%.5f" % p[3], p[0], p[1]))
    elif kind == "FUEL":
        if not online:
            out.append(line("ERR", f[1], "Kein Internet"))
        else:
            out += [line("PRICE", f[1], k + 1, len(STATIONS), s[0], s[1], s[2], s[3], s[4])
                    for k, s in enumerate(STATIONS)]
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--once", action="store_true", help="one round, then exit")
    ap.add_argument("--offline", action="store_true", help="WLAN and internet missing")
    a = ap.parse_args()
    seen = 0
    tmp = tempfile.mkdtemp()
    while True:
        local = os.path.join(tmp, "out.txt")
        r = deploy("get", APP + r"\esp_out.txt", local)
        replies = []
        if r.returncode == 0 and os.path.exists(local):
            data = open(local, encoding="utf-8", errors="replace").read().splitlines()
            if len(data) < seen:          # the shell truncated its file
                seen = 0
            for raw in data[seen:]:
                f = parse(raw)
                if f:
                    print("<", raw)
                    replies += answer(f, not a.offline)
            seen = len(data)
        if replies:
            path = os.path.join(tmp, "in.txt")
            with open(path, "w", encoding="utf-8", newline="") as w:
                w.write("".join(replies))
            deploy("put", path, APP + r"\esp_in.txt")
            for x in replies:
                print(">", x.strip())
        if a.once:
            return 0
        time.sleep(2)


if __name__ == "__main__":
    sys.exit(main())
